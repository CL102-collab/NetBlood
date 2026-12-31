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
#include <memory>
#include <numeric>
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
constexpr int LedgeRise = 82 << 8; // The highest ledge a jump from the ground reaches.
// Shallow water cuts a jump short.
constexpr int WaterClimb = 40 << 8;
// Bound a deliberate fall to a jetpack. Keep a health reserve for
// landing damage and a short run across the floor to collect it.
constexpr int JetpackDrop = 400 << 8;
constexpr double LongestHole = 800.; // What a running player gets across without a jump.
constexpr int AbyssFuel = 500; // What it takes to fly across an abyss and back.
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
    int guards = 0; // How strong the enemies around it are.
};
// Running water heals anyone who drinks it, and never runs dry. A burst toilet
// or hydrant will do, so an intact one is as good as that.
struct Spring
{
    vec3_t pos, aim; // Where to stand, and the water.
    int sector, sprite;
    bool running;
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
    double wayOut = 0.; // Beyond this one, how far a shrunken player has to go until there is room to grow back.
    double anyOut = 0.; // The same if nobody stood in front of the exits.
    bool hop = false; // Line up at pos, then walk straight over to arrival.
    vec3_t seam = pos;
    vec2_t span{}; // Half the extent of the wall, from the seam's middle.
};
// A shut door which the switch the bot is after opens.
struct Doorstep
{
    int tag = 0, sector = -1;
    vec3_t pos{};
};
struct Room
{
    vec3_t center;
    std::vector<Portal> portals;
    bool damaging = false, severeHazard = false, mirror = false, externalOperator = false, moving = false;
    bool low = false; // Whoever grows back in here gets crushed.
    bool blade = false; // Sweeps the room around it.
    double turn = 0.; // A floor which never stops turning, in radians per tick, and what it turns around.
    vec2_t pivot{};
    double hub = 0.; // Radius of what lies in the middle of a ring around the pivot.
    bool water = false, shallow = false, fallArrival = false, deepPit = false, jetpackPit = false, warpShaft = false;
    bool trap = false; // Whoever sets foot in here lets battlelords in.
    bool warpPad = false; // Stepping in here takes the player elsewhere.
    int closing = INT32_MAX; // Ticks until the ceiling comes down on whoever is still in here.
    bool shuts = false; // A door which closes again by itself.
    bool hazardRim = false, concave = false, activeForcefield = false;
    bool flatSlime = false, crawlspace = false, platform = false;
    int activatorTag = 0, lockTag = 0, rotatingPanel = -1, ringTag = 0;
    bool turntable = false, doubleDoor = false;
    bool triggerOnly = false, lift = false, rotating = false, turning = false, warpLift = false;
    int train = -1;
    bool swept = false, sweptNow = false; // Solid trains cross this room, now if they are moving.
    int layout = -1; // Set where a rotating sector can narrow the way.
    bool track = false; // A train stands in this tunnel.
    int rim = -1; // Set where a walk along a drop comes to a dead end.
    bool deadEnd = false; // Nobody gets out of here again after falling in.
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
    bool shut = false; // What it opens has closed again by itself.
    bool slow = false; // The level goes on for two more seconds.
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
    bool firing = false; // A small battlelord or a commander with the gun raised.
    bool stays = false;  // Never leaves its place.
    vec3_t drift{}; // How a rocket should lead it.
    bool dormant = false; // In sight, but still asleep, and out of harm's way until it wakes up.
    bool asleep = false; // It hasn't noticed anyone yet.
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
    uint32_t hit = 0, searched = 0, firedAt = 0;
    int stock = -1, shots = 0; // Explosives left, and spent on this one.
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
    struct Side { vec3_t first, second; int beyond; };
    std::vector<Side> walls; // What stands still, and the room behind it.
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
// Someone who can be seen, but not hit from where the bot stands.
struct Standoff
{
    vec3_t pos{};
    uint32_t since = 0, seenAt = 0, until = 0;
    int target = -1, futile = -1;
    int tally = 0, health = 0;
};
// A battlelord or a commander hits hard at any distance. Only step out of
// cover to shoot, and let the ones which are too far away come closer.
struct Duel
{
    vec3_t cover{}, corner{}; // Out of sight, and the last place in sight.
    int look = -1, foe = -1;
    uint32_t seenAt = 0, inViewAt = 0, waitingSince = 0, restUntil = 0, steppedOutAt = 0;
    uint32_t quietSince = 0, foughtAt = 0; // Nobody has fired or got hurt since then.
    int tally = 0;
    bool active = false, hidden = false, stepOut = false, advance = false;
    bool deeper = false; // Out of sight, but not out of the line of fire yet.
    // A place out of reach of its gun which still shows some of its body.
    vec3_t stand{};
    uint32_t standSearched = 0, standRest = 0;
    uint32_t legsHidden = 0; // Until when a crystal is of no use there.
    bool sniping = false;
};
// Fighting a small boss from the air. Get the weapon ready out of sight.
struct Hover
{
    vec3_t next{}, target{};
    uint32_t startedAt = 0;
    int weapon = -1;
    bool active = false, exposed = false;
};
// Back and forth at a corner in front of a small battlelord. It takes a moment
// from catching sight of a player to its first bullets.
struct Strike
{
    struct Step { vec3_t pos; int16_t sector; uint32_t tick; };
    std::vector<Step> hidden; // Where the player has just been, out of its sight.
    int foe = -1, health = 0, idle = 0; // How often nothing has come of it.
    uint32_t seenAt = 0, goneAt = 0, restUntil = 0;
};
// On the run from a battlelord which is far too close.
struct Evasion
{
    vec3_t spot{};
    int16_t sector = -1;
    int foe = -1, spent = 0;
    uint32_t until = 0, restUntil = 0;
    std::vector<vec3_t> way; // Around the corners, if there is no straight line.
};
// A place to fall back to on the way the bot came, out of sight of the enemies.
// They have to come through the opening one by one.
struct Holdout
{
    vec3_t pos{}, opening{}, next{};
    bool active = false, reached = false;
    bool distant = false; // Get away from a battlelord which comes too close.
};
// Enemies are about to follow the bot around a corner. Greet them with a bomb.
struct Ambush
{
    vec3_t pos{};
    bool active = false, far = false;
};
struct BotState : Layout
{
    struct Barrier { vec3_t a, b; int room; bool open = false; };
    std::vector<Barrier> beyond; // Walls in the adjoining rooms.
    Ambush ambush;
    Holdout holdout;
    Duel duel;
    Hover hover;
    Barricade barricade;
    MineSight mine;
    Peek peek;
    bool reloading = false, canHide = false, noCover = false, farAmbush = false;
    bool launchBlocked = false; // There is no safe way to fire a rocket from here.
    int rayFutile = -1; // And no crystal has got through to this one for quite a while.
    int boltBlocked = -1; // Ice bolts and shrink rays meant for this enemy get caught by something on the way.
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
    std::vector<int> dryWells; // Water which didn't do the bot any good lately.
    int known = 0, furthest = 0;
    uint32_t restocking = 0; // Time since it began to collect supplies for the next level.
    bool mending = false; // It was on its way to do something about its health a moment ago.
    uint32_t age = 0; // Time since the bot came back to life.
    uint32_t gainedAt = 0; // The last time it got further along the way of the previous life.
    uint32_t lostWay = 0; // Time since the bot last knew where to go from here.
    std::vector<std::pair<int, uint32_t>> usedControls; // Tags with the tick of their latest use.
    std::vector<std::pair<int, int>> controlUses; // Tags with the number of times they have been used.
    Doorstep doorstep;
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
    int runTo = -1; // Way out from under a ceiling coming down.
    int cure = -1; // What to heal with after breaking off a fight.
    int spring = -1; // On the way there for a drink.
    bool leaving = false;
    bool retreating = false;
    int enteredFrom = -1, jumpTo = -1, jumpSpeed = 0, surfaceSpeed = 0, cornerPortal = -1, turningTo = -1, shrunkFor = -1, crossing = -1, patrol = -1, dashTo = -1, headingFor = -1, fetching = -1, lastObjective = -1;
    int boarding = -1; // The next room on the way.
    bool warped = false; // Still standing where a transporter has put the bot.
    bool trainDue = false;
    vec3_t landing{}, corner{};
    int pendingControl = -1, engagedTarget = -1, drawn = -1;
    int lastTrain = -1;
    bool alighting = false; // The train has only just stopped, and the doors of the station still have to open.
    std::vector<std::pair<int, uint32_t>> rides; // Train tags with the tick they were last ridden, since the last progress.
    FirstLife firstLife = FirstLife::Active;
    bool lastLife = false, blockedLanding = false;
    bool scavengeForBoss = false, bossNearby = false, seekCover = false;
    bool bossFight = false; // The boss is in sight or was a moment ago.
    bool cornered = false; // Nowhere to fall back to from a small battlelord.
    bool grounded = false, standingClearance = false;
    bool footing = false; // On the ground, or just hopping or going down a step.
    int innerDoor = -1; // A door the bot has started to open.
    bool unsupported = false;
    bool thirsty = false; // Has begun to drink, and isn't done yet.
    std::vector<vec3_t> lords; // Small battlelords which the bot has met, and which are still up.
    bool outgunned = false; // No match for a battlelord with what is left in the guns.
    bool arriving = false;  // Small battlelords are about to land.
    bool poor = false; // Hardly more than a pistol to face them with.
    bool cautious = false;
    bool riding = false;
    bool hasTrapPosition = false;
    uint32_t crossingUntil = 0;
    bool idle = false; // Nothing left to do for a few seconds.
    std::vector<int> spared; // Enemies which the bot could not get at.
    int exitIn = 0; // Ticks until the level ends.
    bool aimless = false; // Nothing left to see or to fetch either.
    int wanted = -1; // The item which the bot is or has just been on its way to.
    bool outOfIdeas = false, shrunk = false, jetpack = false, underwater = false, surfaceWater = false;
    bool down = false, out = false, shielded = false, exiting = false, thrown = false;
    bool windingUp = false, inFlight = false, underFire = false; // About to throw a pipebomb.
    bool desperate = false; // Take any way out, even a deadly drop.
    bool resigned = false; // Nothing new for so long that it is worth a life.
    bool fleeing = false; // Already on the run from a boss.
    vec3_t bossRefuge{};
    bool standGround = false; // Running from the boss has led nowhere.
    int depths = -1; // Water from which to fight the boss.
    vec3_t depthsPos{};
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
// A pipebomb thrown out of the water.
struct WaterThrow
{
    int angle = 0, horizon = 100, hold = 0;
    double closest = Unreachable;
};

// Where could a boss cut off somebody just by standing in the right place? A hall
// with a wide entrance is a trap as well if nobody gets past the boss in there.
constexpr std::array<int, 4> Across{ { 1, 0, -1, 0 } }, Along{ { 0, 1, 0, -1 } };

struct BossGround
{
    static constexpr int Cell = 384;
    int level = -1, x = 0, y = 0, width = 0, height = 0, size = 0;
    std::vector<int> exits; // How far it is from each cell to where there is always a way round, or -1.
    std::vector<uint8_t> ways; // Which of its four neighbors can be reached.

    int at(vec3_t const& pos) const
    {
        if (exits.empty()) return -1;
        int const column = (pos.x - x) / Cell, row = (pos.y - y) / Cell;
        if (pos.x < x || pos.y < y || column >= width || row >= height) return -1;
        if (exits[row * width + column] >= 0) return exits[row * width + column];
        // Too close to a wall for a cell of its own.
        int nearest = -1;
        for (int j = std::max(0, row - 1); j <= std::min(height - 1, row + 1); ++j)
            for (int i = std::max(0, column - 1); i <= std::min(width - 1, column + 1); ++i)
            {
                int const way = exits[j * width + i];
                if (way >= 0 && (nearest < 0 || way < nearest)) nearest = way;
            }
        return nearest;
    }
};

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
    std::shared_ptr<BossGround const> ground;
    std::vector<std::vector<vec3_t>> walkways;
    std::vector<InnerDoor> innerDoors;
    std::vector<DoorControl> controls;
    std::vector<Objective> objectives;
    std::vector<Pickup> pickups;
    std::vector<Spring> springs;
    std::vector<Tripwire> mines;
    std::array<BotState, MAXPLAYERS> players{};
    std::array<int, MAX_WEAPONS> weaponIds{};
    uint32_t tick = 0, mask = 0;
    int splashRadius = 0, height = 0;
    int body = 46 << 8; // Height of a player, as far as a beam is concerned.
    bool duke = false, coop = false, guardedExit = false, bossEncounter = false;
    int miniBosses = 0; // Those still around which a shrink ray works on.
    int commanders = 0; // The same for these.
    std::vector<vec3_t> ambushes; // Where more of them are going to appear.
    int cracks = 0; // Closed walls on the way which only explosives open, two at most.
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
    int innerDoor = -1; // The leaf of a door within a room the bot is about to open.
    int walkFrom = -1, walkTo = -1;
    int jumpTo = -1, patrol = -1, dashTo = -1;
    int hunting = -1; // An enemy to look for around the corner.
    bool catchingUp = false;
    bool restocking = false; // Collecting supplies before leaving the level.
    bool mending = false; // Too weak to leave.
    Doorstep doorstep;
    int spring = -1; // The water, or the fixture which holds it, on the way to a drink.
    bool drinking = false;
    int reached = -1; // Close enough to a room on the way of the previous life.
    int headingFor = -1; // The destination, from before stepping onto a harmful floor.
    int exploring = -1; // A room which the bot has not been in yet.
    bool nearGoal = false;
    int objective = -1, demolitionTarget = -1;
    bool lastResort = false, supply = false;
    int swimDepth = INT32_MAX; // Height at which a swimmer fits through a low opening.
    bool leaving = false; // Making for the exit in spite of the enemies.
    int crossing = -1; // Landing at the far end of a narrow walkway.
    uint32_t crossingUntil = 0;
    int pool = -1, shore = -1, jetpackLanding = -1;
    int panel = -1, panelWall = -1;
    vec3_t leadOffset{}, approach{};
    ObstacleDetour detour;
    DuctRoute duct;
    bool respawn = false, open = false, jump = false, crouch = false, useMedkit = false;
    bool dodging = false; // Trading shots in the open.
    bool withdrawing = false; // Moving away from a battlelord overhead. Don't stop for anything.
    bool staySmall = false; // There is a low passage ahead, and no time to lose.
    int lostPickup = -1; // There is no way any more to the item which it was about to fetch.
    bool fleeing = false; // From a boss.
    vec3_t refuge{}; // Where it runs to.
    bool takeFall = false; // No way around a deadly drop.
    bool leapAhead = false; // On the way to the spot for a jump with a known landing.
    bool useSteroids = false, toggleJetpack = false, placeMine = false, precise = false, defensiveFire = false;
    bool retrySafeWalk = false, retryLongWalk = false, alternateEntry = false;
    bool prioritizeActiveThreats = false, latching = false;
    int mineEscape = -1; // Where to run once the tripmine has been hit.
    bool longThrow = false, ambush = false;
    bool raise = false; // Get the weapon ready before there is a target.
    std::array<vec3_t, 4> way{}; // The next doorways on the route.
    int wayLength = 0;
    vec3_t minePos{};
    bool dash = false; // Don't slow down for the beams of tripmines.
    bool rideShot = false; // Hold fire until a lift is about to hide the bot.
    bool hiding = false; // Behind cover while the weapon reloads.
    bool retreating = false; // On the way to something to heal with.
    bool directAim = false, throwBomb = false, roundingCorner = false, followBend = false, sprint = false, waitingForTransport = false, awaitRay = false;
};
using Decisions = std::array<Plan, MAXPLAYERS>;

// Something out of reach. Repeated failures keep it aside for longer.
struct Failure
{
    int id = -1;
    uint32_t until = 0;
    int count = 0;
    uint32_t shape = 0; // Too tight for a player, unless something moves there.
};
// On the way to an item, the bot has been through this room.
struct PickupPass
{
    int pickup, sector, count;
    uint32_t at, leftAt;
    bool left;
};
struct SlotState
{
    Plan plan;
    uint32_t token = 0, lastProgress = 0, usedDoorAt = 0, enteredAt = 0;
    int nearbyPickup = -1;
    double pickupRange = 0.;
    uint32_t pickupProgress = 0;
    unsigned immediateReturns = 0, pacing = 0;
    std::vector<std::pair<int, int>> falls; // How often did the bot fall out of a room lately?
    uint32_t lastObjectiveAt = 0, busyAt = 0, aimlessUntil = 0;
    int wanted = -1; // The item it has last been on its way to.
    uint32_t wantedAt = 0;
    int lastSector = -1, enteredFrom = -1, enteredBy = -1, entryPickup = -1;
    int wireJump = -1; // Direction of a jump over the beam of a tripmine.
    int leapAngle = -1, leapDelay = -1; // Across a hole, at a run or with a jump after that many ticks.
    uint32_t leapAt = 0;
    int leapTicks = 0; // How long it takes at most.
    uint32_t asideUntil = 0;
    int aside = 0; // The side to step to in front of a switch.
    bool leapAloft = false;
    uint32_t wireJumpAt = 0, flyingAt = 0;
    uint32_t groundAt = 0;
    struct Depths
    {
        int link = -1; // The surface of the water to dive through.
        int boss = -1, tries = 0, failures = 0;
        bool hasStand = false;
        vec3_t stand{};
        WaterThrow best;
        double nearest = Unreachable;
        uint32_t since = 0, standAt = 0, restUntil = 0, metAt = 0, restsAt = 0;
    } depths;
    std::vector<int> spared; // Enemies which the bot could not get at.
    int hunting = -1;
    uint32_t huntingSince = 0;
    int bossSide = 1, bossTurn = 1; // Which way round a boss.
    bool outgunned = false;
    uint32_t noBombAt = 0; // When the bot last had no bomb of its own lying around.
    int growAngle = -1; // The way out while something comes after a shrunken player who is about to grow.
    struct Pace { int id = -1; vec3_t pos{}; uint32_t at = 0; double speed = 30.; };
    std::vector<Pace> paces; // How fast have those close by been moving lately?
    struct { int first = 0, second = 0; uint32_t turnAt = 0, until = 0; } escape; // The way the bot has settled on.
    uint32_t growAt = 0;
    vec3_t hoverPos{}; // In flight, something has been in the way since then.
    uint32_t hoverAt = 0, flyOverUntil = 0;
    vec2d_t flyOver{};
    uint32_t standUntil = 0, desperateUntil = 0, idleUntil = 0, rayAt = 0, inOpenUntil = 0, drawnAt = 0;
    int drawn = -1;
    int rayTarget = -1; // Who the last crystal was meant for.
    int launchTarget = -1; // Who the rocket is meant for.
    struct { int angle = -1; uint32_t until = 0; } dodge; // Where to run from a rocket.
    struct { int angle = -1; uint32_t tick = 0; } strafe; // Where to run from bullets.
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
    std::vector<PickupPass> pickupPasses;
    int lastFailure = -1, consecutiveFailures = 0;
    int lastTrain = -1, trainAccess = 0, ridesAccess = 0;
    std::vector<std::pair<int, uint32_t>> rides;
    uint32_t trainTick = 0;
    uint32_t activeUntil = 0, hitscanFireUntil = 0, thrownAt = 0, hoppedAt = 0, innerDoorAt = 0;
    uint32_t ambushAt = 0, ambushRest = 0, bossUntil = 0, noLaunchUntil = 0, noBoltUntil = 0;
    Standoff standoff;
    Strike strike;
    Evasion evasion;
    bool alone = false; // Nobody else around to fight.
    int heldFire = 0, caughtBolts = 0, noBoltTarget = -1;
    struct { int target = -1, ticks = 0; uint32_t until = 0; vec3_t from{}; } blockedRay; // Crystals held back because of an obstacle.
    int crystals = 0, wakeShots = 0, steady = 0; // For shrinking a battlelord which is still asleep.
    std::vector<std::pair<int, uint32_t>> dryWells; // Springs, and until when to leave them alone.
    int sipHealth = 0;
    uint32_t sipAt = 0;
    Peek peek;
    std::vector<std::pair<int, int>> mineTime; // Ticks spent on a tripmine.
    int ledge = -1, ledgePit = -1; // Last seen standing on the edge of the former.
    std::vector<int> exploreTime; // Ticks spent on the way to an unseen room.
    MineJob mineJob;
    Barricade barricade;
    std::vector<std::pair<int, int>> propTime; // Ticks spent in front of a prop.
    std::vector<std::pair<vec3_t, int16_t>> trail; // Where the bot has walked lately.
    std::vector<vec3_t> airTrail; // The same with the jetpack.
    struct { int id = -1, health = 0, ignored = -1; uint32_t ticks = 0, seenAt = 0, until = 0; } futile; // An enemy which the bot aims at, but never hits.
    struct Vain { int id, health; uint32_t ticks, seenAt, until; };
    std::vector<Vain> vain; // Those which the bot shoots at without any effect.
    uint32_t hoverSince = 0;
    Holdout holdout;
    uint32_t holdStarted = 0, holdSeen = 0, holdReachedAt = 0, holdRest = 0;
    vec3_t holdFailed{}; // Where waiting for them was in vain.
    int nearLord = -1; // The battlelord seen last from up close, and when.
    std::vector<int> metLords;
    vec3_t shelter{}; // From the blast of the pipebomb thrown at that time.
    int shelterSector = -1;
    uint32_t shelterThrow = 0;
    int facedControl = -1; // A control right in front of the bot, which hasn't managed to use it yet.
    uint32_t facedSince = 0, facedAt = 0;
    int windUp = -1; // The shrinker is about to go off, for this battlelord behind the next corner.
    uint32_t windUpRest = 0;
    uint32_t nearLordAt = 0, distantRest = 0;
    int holdAttempts = 0, holdKills = 0;
    int hitscanAttacker = -1;
    FirstLife firstLife = FirstLife::Active;
    bool checkLoadout = false, cautious = false, shortOnAmmo = false;
    std::vector<Failure> failedObjectives, failedPickups;
    int fetching = -1;
    int recentPortal = -1, previousPortal = -1; // The last two different ways out.
    uint32_t previousPortalAt = 0;
    std::vector<std::pair<int, uint32_t>> usedControls;
    std::vector<std::pair<int, int>> controlUses;
    uint32_t knewWayAt = 0, advancedAt = 0, revivedAt = 0;
    uint32_t newsAt = 0; // The last time the bot got any further.
    std::vector<std::pair<int, uint32_t>> choices; // The objectives it has gone for since then.
    uint32_t gainedAt = 0; // The same along the way of the previous life.
    uint32_t restockedFrom = 0, mendingUntil = 0;
    bool restocked = false;
    bool thirsty = false;
    std::vector<int> discovered; // Order in which the sectors were first visited.
    int discoveries = 0; // By previous lives: how many, and the latest one visited again since.
    int known = 0, furthest = 0;
    struct { int from = -1, to = -1, returns = 0, pickup = -1; uint32_t at = 0; } warp; // The latest teleport.
    uint32_t divedAside = 0; // An enemy was in the way below the surface.
    struct { bool small = false, used = false; int found = 0, wasted = 0; } shrinking; // How often it got the bot nowhere.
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
std::vector<bool> deadEnds; // Nobody gets out of here again after falling in.
std::vector<std::pair<int, int>> leaps; // From which room and which of its ledges?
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

// How far away from a tripmine to launch a rocket at it.
double mineLaunchRange(int staticWeapon, int radius)
{
    return projectileSplashRadius(staticWeapon, radius) + (staticWeapon == RPG_WEAPON__STATIC ? 500. : 200.);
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

// Anything that flies breaks a grate. With a small boss behind it, there is no
// time to change weapons afterwards.
int grateWeapon(Snapshot const& world, BotState const& bot)
{
    int const shrinker = world.weaponIds[SHRINKER_WEAPON__STATIC];
    if (world.duke && bot.unsupported && armed(bot, shrinker) && bot.ammo[shrinker] >= 3)
        for (auto const& enemy : bot.threats)
            if (enemy.miniboss && enemy.health > 0 && !enemy.shrunk && !enemy.shrinking && distance(bot.pos, enemy.pos) < 5000.) return shrinker;
    return clearingWeapon(world, bot);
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
    int previous = -1; // The sector before this one.
    int injury = 0; // Damage taken from high drops along the way.
    double reluctance = 0.; // The part of the cost which does not take any time.
    double walked = 0.; // The bare distance covered on foot, and the time spent waiting.
    bool warped = false; // Arrives on a transporter, which only takes the player back after leaving it.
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

// From within a low passage, how far is it to where a shrunken player can grow back?
constexpr double ShrunkPace = 32.;
constexpr double ThrowDuel = 3500.; // An enemy closer than that comes before any demolition.
double escapeRange(Snapshot const& world, BotState const& bot, Portal const** exit = nullptr, bool* guarded = nullptr)
{
    auto const& room = world.rooms[bot.sector];
    if (!room.low || !bot.unsupported || !bot.shrunk) return 0.;
    double least = Unreachable;
    // If there is no time to get to an open exit, try the next best one.
    for (bool const any : { false, true })
    {
        for (auto const& portal : room.portals)
        {
            double const way = distance(bot.pos, portal.pos) + (any ? portal.anyOut : portal.wayOut);
            if (portal.rise > 0 || way >= least) continue;
            least = way;
            if (exit) *exit = &portal;
        }
        if (guarded) *guarded = any;
        if (!any && least > bot.shrunkFor * ShrunkPace) least = Unreachable;
        if (least < Unreachable) break;
    }
    return least;
}

// The way from one place to another in a ring, around what lies in the middle of it.
double ringDistance(double ax, double ay, double bx, double by, double hub)
{
    double const dx = bx - ax, dy = by - ay, range = std::sqrt(dx * dx + dy * dy);
    if (hub <= 0. || range < 1.) return range;
    double const at = clamp(-(ax * dx + ay * dy) / (range * range), 0., 1.);
    double const px = ax + dx * at, py = ay + dy * at;
    if (px * px + py * py >= hub * hub * .96) return range;
    double const ra = std::max(hub, std::hypot(ax, ay)), rb = std::max(hub, std::hypot(bx, by));
    double const angle = std::acos(clamp((ax * bx + ay * by) / std::max(1., std::hypot(ax, ay) * std::hypot(bx, by)), -1., 1.));
    double const arc = angle - std::acos(hub / ra) - std::acos(hub / rb);
    return std::max(range, std::sqrt(ra * ra - hub * hub) + std::sqrt(rb * rb - hub * hub) + hub * std::max(0., arc));
}

// How long is the way from one place to another in this room? A turning floor takes
// whoever stands on it along, and it can be nearly as fast as a running player.
// To get there, head for the place which arrives at the destination with the player.
double legCost(Room const& room, vec3_t const& from, vec3_t const& to, vec3_t* heading = nullptr)
{
    if (heading) *heading = to;
    if (room.turn == 0. && room.hub <= 0.) return distance(from, to);
    double const range = ringDistance(double(from.x) - room.pivot.x, double(from.y) - room.pivot.y, double(to.x) - room.pivot.x, double(to.y) - room.pivot.y, room.hub);
    if (room.turn == 0.) return range;
    constexpr double Pace = 150., Step = 12.;
    double const c = std::cos(room.turn * Step), s = std::sin(room.turn * Step);
    double x = double(from.x) - room.pivot.x, y = double(from.y) - room.pivot.y;
    double const tx = double(to.x) - room.pivot.x, ty = double(to.y) - room.pivot.y;
    double const longest = 2. * std::acos(-1.) / std::abs(room.turn);
    double gap = range;
    for (double t = 0.; t < longest; t += Step)
    {
        double const nx = x * c - y * s, ny = x * s + y * c;
        double const next = ringDistance(nx, ny, tx, ty, room.hub), before = gap - Pace * t, after = next - Pace * (t + Step);
        if (after <= 0.)
        {
            double const time = t + Step * before / std::max(1., before - after);
            if (heading)
            {
                double const cb = std::cos(-room.turn * time), sb = std::sin(-room.turn * time);
                heading->x = room.pivot.x + int(tx * cb - ty * sb);
                heading->y = room.pivot.y + int(tx * sb + ty * cb);
            }
            return Pace * time;
        }
        gap = next;
        x = nx;
        y = ny;
    }
    return Pace * longest;
}

// Which way to run in a ring, or on a floor which turns?
int ringCourse(Room const& room, vec3_t const& from, vec3_t const& to)
{
    vec3_t aim;
    legCost(room, from, to, &aim);
    double const ax = double(from.x) - room.pivot.x, ay = double(from.y) - room.pivot.y;
    double const bx = double(aim.x) - room.pivot.x, by = double(aim.y) - room.pivot.y;
    if (room.hub > 0. && ringDistance(ax, ay, bx, by, room.hub) > std::hypot(bx - ax, by - ay) + 1.)
    {
        // Keep to the ring, a little outside the edge of its hub.
        double const angle = std::atan2(ay, ax) + (ax * by - ay * bx > 0. ? .12 : -.12), radius = std::max(std::hypot(ax, ay), room.hub + 500.);
        aim.x = room.pivot.x + int(radius * std::cos(angle));
        aim.y = room.pivot.y + int(radius * std::sin(angle));
    }
    return direction(from, aim);
}

// Find the first portal on the cheapest path to every reachable sector. Travel
// through closed doors, jumps and damaging floors has an added cost.
// In co-op, keep every useful entrance of a large or winding room. The nearest
// one may only lead straight back out on the way to a distant exit.
using Entrances = std::vector<std::vector<Route>>; // Every useful way into each room.
std::vector<Route> routes(Snapshot const& world, BotState const& bot, bool escaping, std::vector<AvailableControl> const& controls = {},
                          Entrances* ways = nullptr)
{
    std::vector<Route> result(world.rooms.size());
    std::vector<Route> labels;
    std::vector<int> rooms; // Room of each label.
    std::vector<std::vector<int>> entrances(world.rooms.size());
    constexpr int MaxEntrances = 24;
    std::vector<int> settled(world.rooms.size());
    // Is it no farther to walk over from another entrance of this room?
    auto const dominated = [&](Route const& route, int index, int self) {
        auto const& room = world.rooms[index];
        return std::any_of(entrances[index].begin(), entrances[index].end(), [&](int i) {
            auto const& other = labels[i];
            if (i == self || (other.activation && other.activation != route.activation)) return false;
            if (room.warpPad && other.warped != route.warped) return false;
            if (room.divided() && room.side(other.arrival) != room.side(route.arrival)) return false;
            if (room.rim >= 0 && !world.rims[room.rim].connected(other.arrival, route.arrival)) return false;
            if (room.onDeck(other.arrival, world.height) != room.onDeck(route.arrival, world.height)) return false;
            // Riding along can't make it more than about three times as fast.
            double const least = world.coop ? distance(other.arrival, route.arrival) * (room.turn != 0. ? .3 : 1.) : 0.;
            if (other.cost + least > route.cost) return false;
            double const cost = other.cost + (room.turn != 0. || room.hub > 0. ? legCost(room, other.arrival, route.arrival) : least);
            return self < 0 ? cost <= route.cost : cost < route.cost;
        });
    };
    auto const nearLord = [&](vec3_t const& pos) {
        return std::any_of(bot.lords.begin(), bot.lords.end(), [&](vec3_t const& lord) {
            return std::abs(int64_t(pos.z) - lord.z) < 2 * LongDrop && distance(pos, lord) < 3000.; }); };
    using Node = std::pair<double, int>;
    std::priority_queue<Node, std::vector<Node>, std::greater<Node>> open;
    result[bot.sector] = { 0, nullptr, bot.pos };
    labels.push_back(result[bot.sector]);
    rooms.push_back(bot.sector);
    entrances[bot.sector].push_back(0);
    open.emplace(0, 0);
    // Small as it is, how far can the bot go, and how far does it have to?
    bool blocked = false;
    double const small = bot.shrunkFor < 0 ? double(Unreachable) : std::max(bot.shrunkFor * ShrunkPace, escapeRange(world, bot, nullptr, &blocked) + 64.);
    bool const canFly = world.duke && (bot.jetpack || bot.inventory[GET_JETPACK] > 0);
    // Running dry over an abyss is the end.
    bool const canCross = canFly && (bot.jetpack || bot.outOfIdeas || bot.inventory[GET_JETPACK] > AbyssFuel);
    while (!open.empty())
    {
        auto const entry = open.top();
        open.pop();
        int const index = rooms[entry.second];
        auto const& room = world.rooms[index];
        Route const from = labels[entry.second];
        // There can be dozens of them around a ring. The cheapest ones will do.
        if (dominated(from, index, entry.second) || ++settled[index] > (world.rooms[index].hub > 0. ? 8 : MaxEntrances)) continue;
        // Don't plan a shortcut through a pit before collecting the jetpack.
        if (room.jetpackPit && !canFly && from.first) continue;
        for (Portal const& portal : room.portals)
        {
            if (room.divided() && room.side(from.arrival) != room.side(portal.pos)) continue;
            if (room.rim >= 0 && !world.rims[room.rim].connected(from.arrival, portal.pos)) continue;
            if (portal.escapeOnly && !escaping) continue;
            // Nobody walks across a transporter.
            if (room.warpPad && from.first && world.duke && world.coop && !canFly
                && from.warped == (portal.passage == Passage::Transport)) continue;
            if (portal.passage == Passage::Shrunk && !bot.shrunk) continue;
            // Do not get caught in a low passage when growing back. Set out with
            // time to spare, but don't turn round halfway while it is enough.
            if (bot.unsupported && bot.shrunk && (room.low || world.rooms[portal.destination].low)
                && from.walked + distance(from.arrival, portal.pos) + (blocked ? portal.anyOut : portal.wayOut) > small) continue;
            if (portal.passage == Passage::Shrunk && bot.shrunkFor >= 0 && !bot.unsupported
                && from.cost - from.reluctance + distance(from.arrival, portal.pos) > (bot.shrunkFor - 10) * 40.) continue;
            // Only run past a train right behind it, and never into its way.
            if (!from.first && (portal.passage == Passage::Dash ? portal.moving
                : !room.swept && world.rooms[portal.destination].sweptNow)) continue;
            if (from.first && portal.passage == Passage::Dash && !portal.controlTag) continue;
            // Don't run into a trap which is about to shut.
            if (world.rooms[portal.destination].closing != INT32_MAX
                && (from.cost + distance(from.arrival, portal.pos)) / 130. + 12. > world.rooms[portal.destination].closing) continue;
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
            if (room.layout >= 0 && portal.passage == Passage::Walk && (!room.track || distance(from.arrival, portal.pos) > 1024.)
                && !connected(world.layouts[room.layout], from.arrival, portal.pos)) continue;
            if (portal.passage == Passage::CrossSlime && (portal.destination == index || avoiding(bot, portal.shore)))
                continue;
            auto const& destination = world.rooms[portal.destination];
            bool const door = portal.passage == Passage::Door;
            auto const* activation = from.activation;
            double controlCost = 0.;
            // Jumps out of the water are cut short, whatever the waves do.
            if (room.shallow && from.first && bot.unsupported && portal.passage == Passage::Walk && portal.rise > WaterClimb + (24 << 8)
                && !canFly && !above && !destination.water) continue;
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
            if (!above && portal.rise > (!world.coop ? JumpRise : destination.crawlspace ? DuctRise : LedgeRise)
                && !destination.water && !canFly && !door && portal.passage != Passage::LedgeJump) continue;
            // A shrunken player moves too low to step up even a small curb.
            // The bot can wait in front of it until it has grown back.
            double growing = 0.;
            if (world.duke && bot.shrunk && !bot.jetpack && !door && portal.rise > 0)
            {
                if (bot.unsupported && room.low) continue;
                if (bot.unsupported && bot.shrunkFor >= 0)
                    growing = std::max(0., bot.shrunkFor * 32. - (from.cost - from.reluctance) - distance(from.arrival, portal.pos));
                else if (!world.coop || !from.first) continue;
            }
            if (portal.blocker >= 0 && (bot.shrunk || clearingWeapon(world, bot) < 0)) continue;
            // A pit or an active crusher can kill a bot before its next planned move.
            bool const landing = destination.jetpackPit && portal.passage == Passage::Walk
                && bot.health > 40 && portal.rise >= -JetpackDrop && !bot.shrunk;
            if (destination.severeHazard && !room.severeHazard && !landing) continue;
            if (destination.blade && !room.blade && bot.unsupported) continue;
            if (destination.damaging && portal.rise < -DangerousDrop && !canFly
                && (!world.coop || destination.severeHazard) && !landing) continue;
            bool const hardLanding = world.duke && bot.unsupported && !canCross && !ontoDeck && !destination.water && !destination.warpShaft
                && portal.rise < -LongDrop && (portal.passage == Passage::Walk || portal.passage == Passage::Leap);
            int const injury = hardLanding ? fallDamage(-portal.rise + (portal.passage == Passage::Leap ? JumpRise : 0)) : 0;
            if (hardLanding && destination.deadEnd && injury >= 20) continue;
            if (hardLanding && !bot.desperate && injury >= (from.first ? bot.maxHealth - 5 : bot.health)) continue;
            double cost = from.cost + legCost(room, from.arrival, portal.pos) + 128 + controlCost + growing;
            // The bot may find a medkit on the way to a high drop. But if it
            // doesn't, it only turns back at the edge. Prefer any other way.
            double reluctance = hardLanding && (from.first || bot.desperate) && injury >= bot.health ? 30000. : 0.;
            // With a pistol, keep away from a battlelord as long as there is another way.
            if (bot.poor && nearLord(portal.arrival) && !nearLord(from.arrival)) reluctance += 30000.;
            // Nor is anything short of the way on worth letting one in.
            if (bot.unsupported && destination.trap && !room.trap) reluctance += 20000.;
            cost += reluctance;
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
            to.warped = portal.passage == Passage::Transport;
            if (settled[next] < MaxEntrances && !dominated(to, next, -1))
            {
                to = { cost, from.first ? from.first : &portal, to.arrival, activation,
                       from.crossesSlime || portal.passage == Passage::CrossSlime };
                // Player collision can stop us before a shallow door jamb.
                // Keep the usable wall on the route through that recess.
                to.recessedEntry = from.recessedEntry;
                to.previous = index;
                to.warped = portal.passage == Passage::Transport;
                to.injury = from.injury + injury;
                to.reluctance = from.reluctance + reluctance;
                to.walked = from.walked + distance(from.arrival, portal.pos) + growing + (door ? 1200. : 0.);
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
    if (ways)
    {
        ways->assign(world.rooms.size(), {});
        for (size_t i = 0; i < labels.size(); ++i) (*ways)[rooms[i]].push_back(labels[i]);
    }
    return result;
}

// The nearest entrance of a large room may be on the wrong side of it. Take the
// one with the shortest way to the goal.
Route const& bestWay(Route const& nearest, std::vector<Route> const& ways, vec3_t const& goal)
{
    Route const* best = &nearest;
    double least = nearest.cost + distance(nearest.arrival, goal);
    for (auto const& way : ways)
    {
        double const cost = way.cost + distance(way.arrival, goal);
        if (!way.first || way.activation || cost >= least) continue;
        least = cost;
        best = &way;
    }
    return *best;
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
            // Nothing else gets rid of a commander or a battlelord with a single shot.
            if (index == SHRINKER_WEAPON__STATIC && world.duke && world.coop && bot.unsupported && world.commanders + world.miniBosses > 0
                && !armed(bot, world.weaponIds[index])) return 400.f;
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

// How far is it to get out of a place where a boss can corner the player?
int confinement(Snapshot const& world, int sectorNum, vec3_t const& pos)
{
    int const way = world.ground ? world.ground->at(pos) : -1;
    if (way >= 0) return way;
    return world.circuits.empty() || !validSector(sectorNum) || world.circuits[sectorNum] ? 0 : 3000;
}

// Would the boss be at the entrance before the player is out of there again?
bool cutOff(Snapshot const& world, BotState const& bot, int sectorNum, vec3_t const& pos, double trip)
{
    if (!world.ground || !bot.unsupported) return false;
    int const way = confinement(world, sectorNum, pos);
    if (way < 1000) return false;
    return std::any_of(bot.threats.begin(), bot.threats.end(), [&](Threat const& enemy) {
        return enemy.boss && distance(enemy.pos, pos) < 2600. + .5 * (trip + way); });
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
            // Walk around a transporter which is not on the way.
            if (next.warpPad && world.duke && world.coop && bot.unsupported && probe.sector != bot.sector && probe.sector != bot.boarding) score -= 1800.;
            if (next.severeHazard && !world.rooms[bot.sector].severeHazard) score -= 4000.;
            if (next.damaging && !bot.jetpack)
            {
                if (probe.deepDrop && bot.inventory[GET_JETPACK] <= 0) score -= 4000.;
                else if (bot.inventory[GET_BOOTS] <= 0) score -= seekCover || stayOpen ? 1800. : leavingDanger ? 600. : 120.;
            }
        }
        if (stayOpen && moved > 64. && confinement(world, probe.sector, pos) > confinement(world, bot.sector, bot.pos) + 100) score -= 1800.;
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

// Rooms which let small battlelords in as soon as a player sets foot in them.
std::vector<int> trapRooms()
{
    std::vector<int> rooms;
    if (!DUKE) return rooms;
    for (int i = headspritestat[STAT_STANDABLE]; i >= 0; i = nextspritestat[i])
    {
        auto const& plate = sprite[i];
        if (plate.picnum != TOUCHPLATE || !validSector(plate.sectnum) || plate.ang == 512 || actor[i].t_data[0] || actor[i].t_data[1]
            || actor[i].t_data[5] == 1) continue;
        bool trap = false, useful = false;
        for (int j = headspritestat[STAT_FX]; j >= 0; j = nextspritestat[j])
            trap |= sprite[j].picnum == RESPAWN && sprite[j].lotag == plate.lotag && sprite[j].pal && bossTile(sprite[j].hitag) && sprite[j].extra <= 66 - 13;
        if (!trap) continue;
        for (int j = headspritestat[STAT_ACTIVATOR]; j >= 0; j = nextspritestat[j]) useful |= sprite[j].lotag == plate.lotag;
        for (int j = headspritestat[STAT_STANDABLE]; j >= 0; j = nextspritestat[j])
            useful |= sprite[j].picnum == MASTERSWITCH && sprite[j].lotag == plate.lotag;
        if (!useful) rooms.push_back(plate.sectnum);
    }
    return rooms;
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
        && distance(bot.pos, enemy.pos) < 6000.
        // One which is awake is about to come around the corner.
        && (enemy.visible || bot.duel.active || (!enemy.asleep && distance(bot.pos, enemy.pos) < 4000.));
}

// Is one of them up on a ledge, too steep above the bot to take aim at? It has
// no such trouble itself.
Threat const* lordOverhead(BotState const& bot)
{
    constexpr double Comfortable = 150.;
    if (!bot.grounded || bot.underwater || bot.surfaceWater) return nullptr;
    Threat const* nearest = nullptr;
    for (auto const& enemy : bot.threats)
    {
        if (!enemy.miniboss || !enemy.visible || enemy.dormant || enemy.health <= 0 || enemy.shrunk || enemy.shrinking) continue;
        double const range = distance(bot.pos, enemy.pos);
        if (8. * (double(bot.pos.z) - enemy.pos.z) / std::max(1., range) < Comfortable) continue;
        if (!nearest || range < distance(bot.pos, nearest->pos)) nearest = &enemy;
    }
    return nearest;
}

// One crystal takes care of a commander or a small battlelord. Rockets are for
// tough enemies and groups at a distance, the shotgun is for everything else.
bool hasBullets(Snapshot const& world, BotState const& bot);
// From here on a rocket can be launched at someone without getting hurt. The
// small ones of the devastator hardly scratch.
double launchRange(Snapshot const& world, int kind)
{
    return projectileSplashRadius(kind, world.splashRadius) + (kind == DEVISTATOR_WEAPON__STATIC ? 500. : 950.);
}

// Enemies jump back and forth across that line. A launcher which is ready can
// do with less, or the bot would change weapons all the time instead of firing.
double leastLaunchRange(Snapshot const& world, int kind)
{
    return launchRange(world, kind) - (kind == DEVISTATOR_WEAPON__STATIC ? 300. : 500.);
}

// The best gun for whoever shows up next. Stay with the one at hand if it is one.
int goodGun(Snapshot const& world, BotState const& bot)
{
    int best = -1;
    for (int kind : { SHOTGUN_WEAPON__STATIC, CHAINGUN_WEAPON__STATIC })
    {
        int const id = world.weaponIds[kind];
        if (!armed(bot, id) || bot.ammo[id] < (kind == SHOTGUN_WEAPON__STATIC ? 3 : 20)) continue;
        // The shotgun does more harm before the enemy can strike back.
        if (best < 0 || (bot.weapon == id && bot.ammo[world.weaponIds[SHOTGUN_WEAPON__STATIC]] < 8)) best = kind;
    }
    return best;
}

// Bullets are as good against the weak ones. Keep the shells for enforcers.
bool sparingShells(Snapshot const& world, BotState const& bot, int least)
{
    int const shells = world.weaponIds[SHOTGUN_WEAPON__STATIC], chaingun = world.weaponIds[CHAINGUN_WEAPON__STATIC];
    return armed(bot, chaingun) && bot.ammo[chaingun] >= least && bot.ammo[shells] * 10 < bot.maxAmmo[shells] * 7;
}

// Cracked walls don't open without explosives. Don't waste the last ones on
// somebody who can be shot.
bool savedForCracks(Snapshot const& world, BotState const& bot, int kind)
{
    if (kind != RPG_WEAPON__STATIC && kind != DEVISTATOR_WEAPON__STATIC) return false;
    int const needed = world.cracks - bot.ammo[world.weaponIds[HANDBOMB_WEAPON__STATIC]];
    return needed > 0 && bot.ammo[world.weaponIds[kind]] <= needed && hasBullets(world, bot);
}

int soloWeapon(Snapshot const& world, BotState const& bot, Threat const& enemy, double range, bool emergency)
{
    // With nothing but a pistol left against a battlelord, there won't be anyone to open cracks.
    bool const lastResort = enemy.miniboss && !enemy.shrunk && !enemy.shrinking && goodGun(world, bot) < 0;
    auto const loaded = [&](int kind) {
        if (!lastResort && savedForCracks(world, bot, kind)) return false;
        // Under water rockets are slow, and burst close to someone swimming after them.
        if (bot.underwater && range < 4000. && (kind == RPG_WEAPON__STATIC || kind == DEVISTATOR_WEAPON__STATIC)) return false;
        if (kind == SHRINKER_WEAPON__STATIC && bot.rayFutile == enemy.id) return false;
        return armed(bot, world.weaponIds[kind]) && !(bot.boltBlocked == enemy.id && (kind == FREEZE_WEAPON__STATIC || kind == SHRINKER_WEAPON__STATIC)); };
    // One which hasn't noticed the bot yet cannot be missed.
    bool const still = !enemy.velocity.x && !enemy.velocity.y;
    // Nothing else stops a small boss that well, and a crystal can miss. Save
    // enough of them.
    bool const spare = bot.ammo[world.weaponIds[SHRINKER_WEAPON__STATIC]] > 2 * world.miniBosses;
    // Rockets are of no use to a dead player. Keep only a few of them back from
    // those who hit the hardest, and only if there is another good gun.
    bool const guns = goodGun(world, bot) >= 0;
    auto const plenty = [&](int kind) {
        int const id = world.weaponIds[kind];
        return loaded(kind) && !world.bossEncounter && (!guns || bot.ammo[id] > (kind == RPG_WEAPON__STATIC ? 3 : 10));
    };
    bool const brute = (enemy.enforcer || enemy.commander) && !enemy.shrunk && !enemy.shrinking;
    // A few more hits and it is dead. No other weapon is ready that soon.
    if (enemy.miniboss && !enemy.shrunk && !enemy.shrinking && enemy.visible)
        for (int kind : { SHOTGUN_WEAPON__STATIC, CHAINGUN_WEAPON__STATIC, PISTOL_WEAPON__STATIC })
            if (bot.weapon == world.weaponIds[kind] && loaded(kind) && enemy.health <= (kind == PISTOL_WEAPON__STATIC ? 20 : 45)
                && range < (kind == SHOTGUN_WEAPON__STATIC ? 3500. : 6500.)) return kind;
    // Whatever catches a crystal catches a rocket as well. In front of a small
    // boss there is no time to change weapons because of that. But behind a low
    // wall it can't be shrunk at all, and then a rocket at its chest does better.
    bool const drawn = enemy.miniboss && bot.rayFutile != enemy.id && bot.weapon == world.weaponIds[SHRINKER_WEAPON__STATIC] && armed(bot, bot.weapon);
    if ((enemy.miniboss || (enemy.commander && spare)) && enemy.shrinkable && range > (enemy.commander ? 250. : 600.) && range < (still ? 12000. : drawn ? 10000. : enemy.miniboss ? 8000. : 7000.)
        && (drawn || loaded(SHRINKER_WEAPON__STATIC))) return SHRINKER_WEAPON__STATIC;
    // A drone is here before another weapon is ready. Shoot it with whatever is at
    // hand, and otherwise with something which still works from up close.
    if (enemy.drone)
    {
        constexpr double Closing = 126.; // Units per tick
        for (int kind : { SHOTGUN_WEAPON__STATIC, CHAINGUN_WEAPON__STATIC, RPG_WEAPON__STATIC, DEVISTATOR_WEAPON__STATIC, PISTOL_WEAPON__STATIC })
        {
            if (bot.weapon != world.weaponIds[kind] || !loaded(kind)) continue;
            bool const blast = kind == RPG_WEAPON__STATIC || kind == DEVISTATOR_WEAPON__STATIC;
            if (blast ? !bot.launchBlocked && range > launchRange(world, kind) + 3. * Closing : kind != PISTOL_WEAPON__STATIC || !guns || range < 1600. + 22. * Closing) return kind;
        }
        if (guns) return goodGun(world, bot);
    }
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
    // Enforcers wear a player down from afar, where pellets and bullets take ages.
    // One rocket is the end of them, and of whoever stands next to them. Closer up
    // the guns are quicker than changing weapons.
    if (brute && enemy.enforcer)
    {
        bool const salvo = plenty(DEVISTATOR_WEAPON__STATIC) && !bot.launchBlocked
            && range > (bot.weapon == world.weaponIds[DEVISTATOR_WEAPON__STATIC] ? leastLaunchRange(world, DEVISTATOR_WEAPON__STATIC) : launchRange(world, DEVISTATOR_WEAPON__STATIC));
        bool const rocket = plenty(RPG_WEAPON__STATIC) && !bot.launchBlocked
            && range > (bot.weapon == world.weaponIds[RPG_WEAPON__STATIC] ? leastLaunchRange(world, RPG_WEAPON__STATIC) : launchRange(world, RPG_WEAPON__STATIC));
        // Pellets only stop one of them at a time while all the others keep firing.
        auto const many = std::count_if(bot.threats.begin(), bot.threats.end(), [&](Threat const& other) {
            return other.enforcer && other.visible && other.health > 0 && !other.shrunk && !other.shrinking && distance(bot.pos, other.pos) < 6000.; });
        if (many >= 3 && !bot.launchBlocked && !world.bossEncounter && clustered(world, bot, enemy))
            for (int kind : { bot.weapon == world.weaponIds[DEVISTATOR_WEAPON__STATIC] ? DEVISTATOR_WEAPON__STATIC : RPG_WEAPON__STATIC,
                              RPG_WEAPON__STATIC, DEVISTATOR_WEAPON__STATIC })
                if (loaded(kind) && range > (bot.weapon == world.weaponIds[kind] ? leastLaunchRange(world, kind) : launchRange(world, kind))) return kind;
        auto const ready = [&](int kind, int least) { return bot.weapon == world.weaponIds[kind] && loaded(kind) && bot.ammo[bot.weapon] >= least && range < (rocket ? 3800. : 4500.); };
        // One crystal does as well, if the shrinker is at hand because of a commander.
        if (enemy.shrinkable && spare && ready(SHRINKER_WEAPON__STATIC, 6) && range > 600. && range < 3000.
            && std::any_of(bot.threats.begin(), bot.threats.end(), [&](Threat const& other) {
                return other.commander && other.health > 0 && !other.shrunk && !other.shrinking && distance(bot.pos, other.pos) < 7000.; })) return SHRINKER_WEAPON__STATIC;
        // One is harmless as soon as a crystal has caught it. The battlelords come first, though.
        bool const crystal = enemy.shrinkable && loaded(SHRINKER_WEAPON__STATIC) && bot.ammo[world.weaponIds[SHRINKER_WEAPON__STATIC]] > 2 * world.miniBosses + 3
            && range > 600. && range < 3000.;
        if (rocket && (range > (!enemy.visible ? 2500. : ready(SHOTGUN_WEAPON__STATIC, 3) ? 3500. : 0.) || bot.weapon == world.weaponIds[RPG_WEAPON__STATIC])) return RPG_WEAPON__STATIC;
        if (ready(SHOTGUN_WEAPON__STATIC, 1)) return SHOTGUN_WEAPON__STATIC;
        if (crystal && bot.weapon == world.weaponIds[SHRINKER_WEAPON__STATIC]) return SHRINKER_WEAPON__STATIC;
        if (salvo && bot.weapon == world.weaponIds[DEVISTATOR_WEAPON__STATIC]) return DEVISTATOR_WEAPON__STATIC;
        // It is no use to change weapons for one or two shells.
        if (range < 4500. && loaded(SHOTGUN_WEAPON__STATIC) && bot.ammo[world.weaponIds[SHOTGUN_WEAPON__STATIC]] >= 3) return SHOTGUN_WEAPON__STATIC;
        // Bullets keep the bot in plain sight for a lot longer than anything else.
        // They cost more than twice as much health as whatever is left here.
        if (crystal) return SHRINKER_WEAPON__STATIC;
        if (salvo && range < 6000.) return DEVISTATOR_WEAPON__STATIC;
        if (rocket) return RPG_WEAPON__STATIC;
        if (enemy.visible && range < 2300. && ready(CHAINGUN_WEAPON__STATIC, 15)) return CHAINGUN_WEAPON__STATIC;
        if (range < 7000. && loaded(CHAINGUN_WEAPON__STATIC) && bot.ammo[world.weaponIds[CHAINGUN_WEAPON__STATIC]] >= 15) return CHAINGUN_WEAPON__STATIC;
        if (salvo) return DEVISTATOR_WEAPON__STATIC;
        if (range < 5500. && loaded(CHAINGUN_WEAPON__STATIC)) return CHAINGUN_WEAPON__STATIC;
    }
    // They jump back and forth, and don't wait while another weapon comes up.
    // That takes longer than a few shots with the one at hand. Stick to it as
    // long as it can do the job at all. A commander takes a lot more than that.
    if (brute)
        for (int kind : { RPG_WEAPON__STATIC, DEVISTATOR_WEAPON__STATIC, SHOTGUN_WEAPON__STATIC, CHAINGUN_WEAPON__STATIC, FREEZE_WEAPON__STATIC })
        {
            if (bot.weapon != world.weaponIds[kind] || !loaded(kind)) continue;
            bool const blast = kind == RPG_WEAPON__STATIC || kind == DEVISTATOR_WEAPON__STATIC;
            if (blast ? plenty(kind) && !bot.launchBlocked && range > leastLaunchRange(world, kind)
                      : range < (enemy.commander ? 3000. : kind == FREEZE_WEAPON__STATIC ? 4000. : 5500.)
                          && (kind != FREEZE_WEAPON__STATIC || range > 700.)) return kind;
        }
    if (brute && !bot.launchBlocked)
        for (int kind : { bot.ammo[world.weaponIds[DEVISTATOR_WEAPON__STATIC]] >= 20 ? DEVISTATOR_WEAPON__STATIC : RPG_WEAPON__STATIC,
                          RPG_WEAPON__STATIC, DEVISTATOR_WEAPON__STATIC })
            if (plenty(kind) && range > launchRange(world, kind)) return kind;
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
    // A battlelord keeps firing until the last bullet has hit him. One more rocket ends it.
    bool const tough = enemy.health >= 150 || (enemy.miniboss && !enemy.shrunk) || (enemy.health >= 75 && (emergency || clustered(world, bot, enemy)));
    for (int kind : { RPG_WEAPON__STATIC, DEVISTATOR_WEAPON__STATIC })
    {
        if (save || !loaded(kind) || (bot.launchBlocked && !enemy.miniboss) || range <= (enemy.miniboss ? leastLaunchRange(world, kind) + (bot.weapon == world.weaponIds[kind] ? 0. : 200.)
                : projectileSplashRadius(kind, world.splashRadius) + (enemy.health >= 150 ? 900. : 1200.))) continue;
        int const id = world.weaponIds[kind];
        // Pellets spread too much at a distance.
        if (tough || (enemy.health >= 75 && range > 4500. && bot.ammo[id] * 4 >= bot.maxAmmo[id])) return kind;
    }
    bool const shotgun = loaded(SHOTGUN_WEAPON__STATIC);
    if (sparingShells(world, bot, bot.weapon == world.weaponIds[CHAINGUN_WEAPON__STATIC] ? 15 : 40) && !tough) return CHAINGUN_WEAPON__STATIC;
    if (shotgun && range < (bot.weapon == world.weaponIds[SHOTGUN_WEAPON__STATIC] ? 6000. : 5000.)) return SHOTGUN_WEAPON__STATIC;
    if (loaded(CHAINGUN_WEAPON__STATIC)) return CHAINGUN_WEAPON__STATIC;
    // Better than a pistol, as long as there is plenty left.
    for (int kind : { DEVISTATOR_WEAPON__STATIC, RPG_WEAPON__STATIC })
        if (!save && loaded(kind) && !bot.launchBlocked && enemy.health >= 50 && bot.ammo[world.weaponIds[kind]] * 4 >= bot.maxAmmo[world.weaponIds[kind]]
            && range > projectileSplashRadius(kind, world.splashRadius) + 1200.) return kind;
    if (loaded(PISTOL_WEAPON__STATIC)) return PISTOL_WEAPON__STATIC;
    if (shotgun) return SHOTGUN_WEAPON__STATIC;
    // Out of bullets. Whatever still goes off is better than a kick.
    for (int kind : { DEVISTATOR_WEAPON__STATIC, RPG_WEAPON__STATIC })
        if (loaded(kind) && !bot.launchBlocked && range > launchRange(world, kind)) return kind;
    // But nobody else is worth a crystal which a battlelord still needs.
    bool const enough = bot.ammo[world.weaponIds[SHRINKER_WEAPON__STATIC]] > world.miniBosses + 2;
    if (range > 600. && enemy.shrinkable && loaded(SHRINKER_WEAPON__STATIC)
        && (spare || enemy.miniboss || (enough && range < (enemy.health > 50 ? 3000. : 1500.)))) return SHRINKER_WEAPON__STATIC;
    if (range < 700.) return KNEE_WEAPON__STATIC;
    // Its bolts bounce back from walls.
    return range > 1500. && loaded(FREEZE_WEAPON__STATIC) ? FREEZE_WEAPON__STATIC : -1;
}

// Nothing gets fired while the weapons change. Let the one which is coming up go
// off at least once, as long as it does any harm to whoever is the target now.
int keepDrawn(Snapshot const& world, BotState const& bot, Threat const& enemy, double range, int kind)
{
    if (bot.drawn < 0 || kind < 0 || !armed(bot, bot.drawn)) return kind;
    bool const crystal = kind == SHRINKER_WEAPON__STATIC;
    // Against a battlelord only the best weapon will do.
    if (std::any_of(bot.threats.begin(), bot.threats.end(), [&](Threat const& lord) { return lordAround(bot, lord); })) return kind;
    for (int last : { SHOTGUN_WEAPON__STATIC, CHAINGUN_WEAPON__STATIC, SHRINKER_WEAPON__STATIC, FREEZE_WEAPON__STATIC,
                      RPG_WEAPON__STATIC, DEVISTATOR_WEAPON__STATIC })
    {
        if (world.weaponIds[last] != bot.drawn) continue;
        bool useful = false;
        if (last == SHOTGUN_WEAPON__STATIC) useful = !crystal && range < 4500.;
        else if (last == CHAINGUN_WEAPON__STATIC) useful = !crystal && range < 7000.;
        else if (last == SHRINKER_WEAPON__STATIC)
            useful = enemy.shrinkable && enemy.health >= 50 && bot.boltBlocked != enemy.id && range > (enemy.commander ? 250. : 600.) && range < 5000.
                && bot.ammo[bot.drawn] > 2 * world.miniBosses;
        else if (last == FREEZE_WEAPON__STATIC) useful = !crystal && bot.boltBlocked != enemy.id && range > 900. && range < 3500.;
        else useful = enemy.health >= 50 && !bot.launchBlocked && range > leastLaunchRange(world, last);
        return useful ? last : kind;
    }
    return kind;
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
        // An egg does no harm for now, unlike someone with a gun around the corner.
        if (soloFight && enemy.egg && range > 300.
            && std::any_of(bot.threats.begin(), bot.threats.end(), [&](Threat const& other) {
                return (other.enforcer || other.commander) && other.health > 0 && !other.shrunk && !other.shrinking && distance(bot.pos, other.pos) < 3000.; })) continue;
        // A turret can't follow. Don't face the lord behind the next corner with the wrong weapon because of one.
        if (soloFight && enemy.health <= 1 && range > 700. && bot.weapon == world.weaponIds[SHRINKER_WEAPON__STATIC] && armed(bot, bot.weapon)
            && std::any_of(bot.threats.begin(), bot.threats.end(), [&](Threat const& lord) {
                return lord.miniboss && lord.health > 0 && !lord.shrunk && !lord.shrinking && distance(bot.pos, lord.pos) < 9000.; })) continue;
        // Neither are the weak ones worth putting away the crystal meant for it.
        if (soloFight && !enemy.miniboss && enemy.health <= 50 && range > (bot.duel.active ? 700. : 2500.)
            && bot.weapon == world.weaponIds[SHRINKER_WEAPON__STATIC] && armed(bot, bot.weapon)
            && (bot.duel.active || std::any_of(bot.threats.begin(), bot.threats.end(), [&](Threat const& lord) { return lordAround(bot, lord); }))) continue;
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
        // Nothing takes a boss down as fast as the Devastator, and one which is hit all the time hardly shoots back.
        bool const soloBoss = world.duke && world.coop && enemy.boss && bot.unsupported;
        if ((enemy.boss ? bot.unsupported : enemy.health >= 250) || gun < 0 || useSplash)
            for (int rocket : { soloBoss ? DEVISTATOR_WEAPON__STATIC : RPG_WEAPON__STATIC, soloBoss ? RPG_WEAPON__STATIC : DEVISTATOR_WEAPON__STATIC })
                if (armed(bot, world.weaponIds[rocket])
                    && range > projectileSplashRadius(rocket, world.splashRadius) + (soloBoss && rocket == DEVISTATOR_WEAPON__STATIC ? 800. : 1200.))
                {
                    kind = rocket;
                    break;
                }
        if (world.duke && soloFight) kind = soloWeapon(world, bot, enemy, range, emergency);
        if (kind < 0 && range < 700.) kind = KNEE_WEAPON__STATIC;
        if (kind < 0 && bot.boltBlocked != enemy.id && armed(bot, world.weaponIds[FREEZE_WEAPON__STATIC])) kind = FREEZE_WEAPON__STATIC;
        // It does nothing to a real boss.
        if (kind < 0 && range > 1200. && !soloFight && !(enemy.boss && bot.unsupported) && armed(bot, world.weaponIds[SHRINKER_WEAPON__STATIC])) kind = SHRINKER_WEAPON__STATIC;
        if (world.duke && soloFight) kind = keepDrawn(world, bot, enemy, range, kind);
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
        plan.leadOffset = plan.directAim ? vec3_t{} : leadOffset(bot.pos, enemy.pos, enemy.drift, speed);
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

bool nextBend(BotState const& bot, Portal const* edge, vec3_t goal, vec3_t& waypoint, CornerTurn& turn, bool inFront = false)
{
    if (bot.bends.empty()) return false;
    auto const passable = [&](vec3_t const& a, vec3_t const& b) {
        if (!clearWalk(bot, a, b, !bot.cliff)) return false;
        double const dx = double(b.x) - a.x, dy = double(b.y) - a.y;
        for (auto const& line : bot.beyond)
        {
            if (edge && line.room == edge->destination) continue;
            double const x = double(line.a.x) - a.x, y = double(line.a.y) - a.y;
            double const u = double(line.b.x) - line.a.x, v = double(line.b.y) - line.a.y;
            double const cross = dx*y - dy*x, d = dx*v - dy*u, t = x*v - y*u;
            if (cross * (cross+d) > 0. || t * (t-d) >= 0.) continue;
            if (!line.open) return false;
            // Cutting across the corner of a third room is fine. What looks like a
            // straight way through several of them most likely isn't one.
            double const leaves = t / d;
            double back = 2.;
            for (auto const& wall : bot.outline)
            {
                if (wall.blocking) continue;
                double const x = double(wall.a.x) - a.x, y = double(wall.a.y) - a.y;
                double const u = double(wall.b.x) - wall.a.x, v = double(wall.b.y) - wall.a.y;
                double const cross = dx*y - dy*x, d = dx*v - dy*u, t = x*v - y*u;
                if (cross * (cross+d) <= 0. && t * (t-d) < 0. && t / d > leaves) back = std::min(back, t / d);
            }
            if (back <= 1. && (back - leaves) * std::hypot(dx, dy) > 1024.) return false;
        }
        return true;
    };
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
    if (passable(bot.pos, goal))
    {
        waypoint = goal;
        return bot.cliff || (inFront && distance(bot.pos, goal) > 128.);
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
            if (candidate >= cost[j] || !passable(points[i], points[j])) continue;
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

// Without them, a cracked wall can be the end of the way. Whatever else needs
// blowing up gets what is left.
bool spareExplosives(Snapshot const& world, BotState const& bot)
{
    if (!hasExplosives(world, bot)) return false;
    if (!bot.unsupported || !world.cracks || bot.thrown || bot.outOfIdeas) return true;
    int stock = bot.ammo[world.weaponIds[HANDBOMB_WEAPON__STATIC]];
    for (int kind : { RPG_WEAPON__STATIC, DEVISTATOR_WEAPON__STATIC })
        if (armed(bot, world.weaponIds[kind])) stock += bot.ammo[world.weaponIds[kind]];
    return stock > world.cracks;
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
bool leadsPastLord(BotState const& bot, Pickup const& item, std::vector<Route> const& paths)
{
    return std::any_of(bot.lords.begin(), bot.lords.end(), [&](vec3_t const& lord) {
        bool past = distance(item.pos, lord) < 2500.;
        for (int at = item.sector, steps = 0; !past && at != bot.sector && at >= 0 && steps < 128; at = paths[at].previous, ++steps)
            past = std::abs(int64_t(paths[at].arrival.z) - lord.z) < 2 * LongDrop && distance(paths[at].arrival, lord) < 2500.;
        return past;
    });
}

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
                int const weapon = world.weaponIds[kind];
                // Without any other bullets, even those of the pistol are worth the way.
                if (kind == PISTOL_WEAPON__STATIC && goodGun(world, bot) < 0) return bot.ammo[weapon] < 24;
                if (kind != SHOTGUN_WEAPON__STATIC && kind != CHAINGUN_WEAPON__STATIC && kind != RPG_WEAPON__STATIC
                    && kind != DEVISTATOR_WEAPON__STATIC && kind != SHRINKER_WEAPON__STATIC
                    && (kind != HANDBOMB_WEAPON__STATIC || bot.ammo[weapon] >= 8)) return false;
                bool const owned = bot.ownedWeapons & BIT(weapon);
                return owned ? !item.weaponStays && bot.ammo[weapon] < bot.maxAmmo[weapon] * 2 / 3 : item.kind == PickupKind::Weapon;
            }
            default: return false;
        }
    };
    double const onward = paths[exit.sector].cost;
    // There is little to win with a pistol. Better arms are worth any way as
    // long as it doesn't lead past a battlelord.
    // Some arrive on a level with no more than that.
    bool const poor = bot.poor && (bot.firstLife != FirstLife::Active || !bot.lords.empty() || firepower(world, bot) < 400.);
    auto const pastLord = [&](Pickup const& item) { return leadsPastLord(bot, item, paths); };
    bool const rearming = poor || (!leaving && bot.firstLife != FirstLife::Active);
    int const strength = (bot.health + bot.inventory[GET_SHIELD] / 2 + bot.inventory[GET_FIRSTAID]) * 100 / std::max(1, bot.maxHealth);
    // A high drop costs health as well, and leads away from what was left behind.
    int const injury = paths[exit.sector].injury;
    bool const hurt = strength < 70 || (injury && bot.health - injury < 40);
    // The worse the bot is off, the further back it goes.
    double const mendingRange = clamp(30000. + (70 - strength) * 2000., 30000., leaving ? 120000. : 90000.);
    std::vector<std::pair<double, int>> trips;
    bool const outgunned = rearming && !armed(bot, world.weaponIds[RPG_WEAPON__STATIC]) && !armed(bot, world.weaponIds[DEVISTATOR_WEAPON__STATIC])
        && !armed(bot, world.weaponIds[SHRINKER_WEAPON__STATIC])
        && std::any_of(bot.threats.begin(), bot.threats.end(), [](Threat const& enemy) { return enemy.miniboss && enemy.health > 0 && !enemy.shrunk; });
    std::vector<int> ahead; // Arms which may lie along the way, however far it is.
    for (size_t i = 0; i < world.pickups.size(); ++i)
    {
        auto const& item = world.pickups[i];
        if (!item.available || avoidingPickup(bot, item.sprite) || !lacking(item)
            || paths[item.sector].cost == Unreachable) continue;
        if (poor && pastLord(item)) continue;
        // Finish a trip which has begun, even if it turns out to be a bit longer.
        double const trip = travel(paths, item.sector, item.pos) * (item.sprite == bot.fetching ? .7 : 1.);
        bool const shrinker = item.kind == PickupKind::Weapon && item.kindIndex == SHRINKER_WEAPON__STATIC;
        // Better armed enemies ask for more than what lies around in familiar places.
        bool const gun = poor && item.kind == PickupKind::Weapon;
        bool const arms = rearming && (bot.discovered[item.sector] || gun
                || (outgunned && item.kind == PickupKind::Weapon && item.kindIndex != SHOTGUN_WEAPON__STATIC))
            && (item.kind == PickupKind::Weapon || item.kind == PickupKind::Ammo || item.kind == PickupKind::Armor || recoveryPickup(item));
        // A bot which is badly hurt won't survive the next fight.
        // Nor will it get far on the next level, which it enters as it leaves this one.
        bool const mending = (leaving ? strength < 80 || bot.health * 10 < bot.maxHealth * 9 : hurt) && (recoveryPickup(item) || item.kind == PickupKind::Armor);
        // What raises it far above the usual limit helps before there is any need.
        bool const boost = item.kind == PickupKind::Health && item.value >= 50.f && item.guards <= (leaving ? 4 : 2);
        bool const crystals = !leaving && item.kind == PickupKind::Ammo && item.kindIndex == SHRINKER_WEAPON__STATIC;
        if (rearming && item.kind == PickupKind::Weapon && trip < onward + 10000. && onward != Unreachable) ahead.push_back(int(i));
        if (boost && trip < (bot.discovered[item.sector] ? leaving ? 70000. : 25000. : leaving ? 35000. : 12000.))
        {
            trips.emplace_back(trip, int(i));
            continue;
        }
        if (!leaving && !shrinker && !arms && !mending && !crystals) continue;
        // Rooms which are new to the bot can hold more enemies. So can those on the
        // way to the objective, and it won't get past any of them half dead.
        if (trip < (gun ? 120000. : arms ? 50000. : mending ? (bot.discovered[item.sector] ? mendingRange : clamp(14000. + (75 - strength) * 1000., 14000., 50000.) * (item.value >= 50 ? 1.5 : 1.)) : !leaving ? (shrinker || (crystals && bot.ammo[world.weaponIds[SHRINKER_WEAPON__STATIC]] <= 10) ? 24000. : 14000.) : shrinker ? 45000. : bot.discovered[item.sector] ? 30000. : 18000.)) trips.emplace_back(trip, int(i));
    }
    std::sort(trips.begin(), trips.end());
    if (trips.empty() && !ahead.empty())
    {
        auto const cost = [&](int item) { return travel(paths, world.pickups[item].sector, world.pickups[item].pos); };
        std::sort(ahead.begin(), ahead.end(), [&](int a, int b) { return cost(a) < cost(b); });
        for (size_t n = 0; n < ahead.size() && n < 3; ++n)
        {
            BotState there = bot;
            there.sector = world.pickups[ahead[n]].sector;
            there.pos = world.pickups[ahead[n]].pos;
            if (cost(ahead[n]) + routes(world, there, false)[exit.sector].cost < onward + 15000.) return ahead[n];
        }
    }
    // Never go where there is no way back from.
    for (size_t n = 0; n < trips.size() && n < 3; ++n)
    {
        auto const& item = world.pickups[trips[n].second];
        if (leaving && item.sector == bot.sector) return trips[n].second;
        BotState there = bot;
        there.sector = item.sector;
        there.pos = item.pos;
        auto const back = routes(world, there, false);
        double const extra = item.sprite == bot.fetching ? 10000. : 0.;
        double const detour = item.kind == PickupKind::Health && item.value >= 50.f ? 25000. : 10000.;
        if (back[exit.sector].cost < extra + (leaving ? std::max(60000., onward + 15000.) : onward + detour)) return trips[n].second;
        bool const mending = hurt && (!leaving || recoveryPickup(item) || item.kind == PickupKind::Armor);
        if ((rearming || mending) && back[exit.sector].cost != Unreachable && (poor || back[bot.sector].cost < std::max(60000., 1.5 * trips[n].first))) return trips[n].second;
    }
    return -1;
}

// The wounds of a boss don't heal, and it is of no use to keep an empty gun
// pointed at it. Where are the best arms to go on with? They are also worth a trip
// before a fight which can't be won with what is at hand.
int bossArms(Snapshot const& world, BotState const& bot, std::vector<Route> const& paths)
{
    if (!world.duke || !world.coop || !bot.unsupported || !world.bossEncounter || bot.shrunk || bot.shielded || bot.jetpack) return -1;
    auto const target = std::find_if(world.objectives.begin(), world.objectives.end(), [](Objective const& obj) { return obj.task == Task::Boss; });
    if (target == world.objectives.end()) return -1;
    double health = 4500.;
    bool seen = false;
    for (auto const& enemy : bot.threats)
        if (enemy.id == target->sprite)
        {
            if (enemy.health > 0) health = enemy.health;
            seen = enemy.visible;
        }
        else if (enemy.visible && enemy.miniboss) return -1;
    auto const& boss = target->pos;
    double const power = firepower(world, bot);
    if (power >= (bot.bossFight || seen ? 150. : std::min(.8 * health, bot.fetching >= 0 ? 2500. : 2000.))) return -1;
    double const range = distance(bot.pos, boss);
    auto const exposed = [&](Pickup const& item) {
        bool past = distance(item.pos, boss) < 2600.;
        for (int at = item.sector, steps = 0; !past && at != bot.sector && at >= 0 && steps < 128; at = paths[at].previous, ++steps)
            past = distance(paths[at].arrival, boss) < std::min(range, 2400.);
        return past;
    };
    double best = 0.;
    int choice = -1;
    for (size_t i = 0; i < world.pickups.size(); ++i)
    {
        auto const& item = world.pickups[i];
        if (!item.available || avoidingPickup(bot, item.sprite) || paths[item.sector].cost == Unreachable) continue;
        if (item.kind != PickupKind::Weapon && item.kind != PickupKind::Ammo) continue;
        int const kind = item.kindIndex, weapon = kind >= 0 && kind < int(world.weaponIds.size()) ? world.weaponIds[kind] : -1;
        double shot = 0., box = 0.;
        switch (kind)
        {
            case PISTOL_WEAPON__STATIC: shot = 5., box = 60.; break;
            case SHOTGUN_WEAPON__STATIC: shot = 40., box = 400.; break;
            case CHAINGUN_WEAPON__STATIC: shot = 6., box = 300.; break;
            case RPG_WEAPON__STATIC: shot = 120., box = 600.; break;
            case DEVISTATOR_WEAPON__STATIC: shot = 30., box = 450.; break;
        }
        if (weapon < 0 || shot <= 0. || bot.ammo[weapon] >= bot.maxAmmo[weapon] * (power < 150. ? 1. : .75)) continue;
        bool const owned = bot.ownedWeapons & BIT(weapon);
        if (item.kind == PickupKind::Weapon ? owned && item.weaponStays : !owned) continue;
        // Ammunition collected earlier makes a gun all the more valuable.
        double const gain = std::min(box + (owned ? 0. : shot * bot.ammo[weapon]), 2. * health);
        double const trip = travel(paths, item.sector, item.pos);
        if (trip > 120000. || exposed(item)) continue;
        double const score = gain / (4000. + trip) * (item.sprite == bot.fetching ? 1.5 : 1.);
        if (score <= best) continue;
        best = score;
        choice = int(i);
    }
    if (choice < 0) return -1;
    // Never go where there is no way back from.
    BotState there = bot;
    there.sector = world.pickups[choice].sector;
    there.pos = world.pickups[choice].pos;
    return routes(world, there, false)[target->sector].cost != Unreachable ? choice : -1;
}

// With nothing better to heal with around, have a drink before the next fight,
// or before going on to the next level.
int chooseSpring(Snapshot const& world, BotState const& bot, int exit, std::vector<Route> const& paths, bool leaving)
{
    if (!world.duke || !bot.unsupported || bot.shrunk || world.springs.empty() || bot.discovered.size() != world.rooms.size()) return -1;
    int const lacking = bot.maxHealth - bot.health;
    if (lacking <= 0 || (!bot.thirsty && lacking < (leaving ? 15 : 40))) return -1;
    double const range = leaving ? 40000. + lacking * 800. : bot.thirsty ? 30000. : lacking * 700.;
    double nearest = range;
    int best = -1;
    for (size_t i = 0; i < world.springs.size(); ++i)
    {
        auto const& spring = world.springs[i];
        if (std::find(bot.dryWells.begin(), bot.dryWells.end(), spring.sprite) != bot.dryWells.end()) continue;
        if (paths[spring.sector].cost == Unreachable || (!bot.discovered[spring.sector] && !leaving && paths[spring.sector].cost > 14000.)) continue;
        double const trip = travel(paths, spring.sector, spring.pos) + (spring.running ? 0. : 300.);
        if (trip >= nearest) continue;
        nearest = trip;
        best = int(i);
    }
    if (best < 0 || nearest < 3000.) return best;
    BotState there = bot;
    there.sector = world.springs[best].sector;
    there.pos = world.springs[best].pos;
    auto const back = routes(world, there, false);
    return back[exit].cost < 120000. && back[bot.sector].cost != Unreachable ? best : -1;
}

// A single crystal takes a battlelord out of the fight. If the shrinker lies
// behind a door which a switch nearby opens, use that switch first.
// Such doors often close again soon. Once the switch has been used, wait right in front of the door.
Objective const* supplyLock(Snapshot const& world, BotState const& bot, Objective const* goal, std::vector<Route> const& paths, Doorstep& door, bool& hurry)
{
    constexpr double Detour = 20000.;
    int const shrinker = world.weaponIds[SHRINKER_WEAPON__STATIC];
    if (!world.duke || !bot.unsupported || bot.shrunk || world.bossEncounter || bot.health < 40
        || (armed(bot, shrinker) && bot.ammo[shrinker] > 10)) return nullptr;
    bool const owned = bot.ownedWeapons & BIT(shrinker);
    // Without one, the next level is a lot harder. There is no hurry to get there.
    bool const leaving = goal && (goal->task == Task::Exit || goal->task == Task::Button);
    int const goalSector = goal ? goal->sector : bot.sector;
    auto const usedAt = [&](int tag) {
        return std::find_if(bot.usedControls.begin(), bot.usedControls.end(), [&](auto const& entry) { return entry.first == tag; }); };
    if (bot.doorstep.tag)
    {
        door = bot.doorstep;
        auto const lately = usedAt(door.tag);
        hurry = lately != bot.usedControls.end() && world.tick - lately->second < 5 * TickRate && paths[door.sector].cost < Detour
            && std::none_of(world.pickups.begin(), world.pickups.end(), [&](Pickup const& item) {
                return item.available && item.kindIndex == SHRINKER_WEAPON__STATIC && item.kind == (owned ? PickupKind::Ammo : PickupKind::Weapon)
                    && paths[item.sector].cost < Detour; });
        if (hurry) return nullptr;
    }
    for (auto const& item : world.pickups)
    {
        if (!item.available || item.kindIndex != SHRINKER_WEAPON__STATIC || item.kind != (owned ? PickupKind::Ammo : PickupKind::Weapon)
            || paths[item.sector].cost != Unreachable || avoidingPickup(bot, item.sprite)) continue;
        // Look for the way out of the closet, with at most one lock on it.
        std::vector<int> inside{ item.sector };
        int lock = 0, outside = -1;
        bool shuts = false, tangled = false;
        Portal const* entrance = nullptr;
        for (size_t n = 0; n < inside.size() && inside.size() < 12 && outside < 0; ++n)
            for (auto const& portal : world.rooms[inside[n]].portals)
            {
                auto const& next = world.rooms[portal.destination];
                if (portal.rise > bot.step || portal.blocker >= 0 || std::find(inside.begin(), inside.end(), portal.destination) != inside.end()) continue;
                if (next.damaging || next.severeHazard || next.deepPit) continue;
                if (portal.controlTag)
                {
                    tangled |= lock && lock != portal.controlTag;
                    lock = portal.controlTag;
                    shuts |= next.shuts;
                }
                if (paths[portal.destination].cost != Unreachable)
                {
                    outside = portal.destination;
                    entrance = &portal;
                    break;
                }
                inside.push_back(portal.destination);
            }
        if (outside < 0 || !lock || tangled) continue;
        auto const lately = usedAt(lock);
        if (lately != bot.usedControls.end())
        {
            auto const uses = std::find_if(bot.controlUses.begin(), bot.controlUses.end(), [&](auto const& entry) { return entry.first == lock; });
            uint32_t const age = world.tick - lately->second;
            // Try again if it had shut before the bot got there, but not forever.
            if (age < (uses != bot.controlUses.end() && uses->second < 4 ? 8 * TickRate : 2 * ControlRestTicks)) continue;
        }
        // Don't get locked in.
        auto const opens = [&](Objective const& control) { return control.tag == lock && (control.task == Task::Switch || control.task == Task::Trigger); };
        if (shuts && std::none_of(world.objectives.begin(), world.objectives.end(), [&](Objective const& control) {
                return opens(control) && std::find(inside.begin(), inside.end(), control.sector) != inside.end(); })) continue;
        Objective const* nearest = nullptr;
        double least = owned ? Detour : leaving ? 3. * Detour : 1.5 * Detour;
        for (auto const& control : world.objectives)
        {
            if (!opens(control) || (control.access & ~bot.accessMask)
                || std::find(bot.avoidObjectives.begin(), bot.avoidObjectives.end(), control.sprite) != bot.avoidObjectives.end()) continue;
            double const trip = travel(paths, control.sector, control.pos);
            if (trip < least) least = trip, nearest = &control;
        }
        if (!nearest || (goal && nearest->sprite == goal->sprite)) continue;
        BotState there = bot;
        there.sector = nearest->sector;
        there.pos = nearest->aim;
        auto const onward = routes(world, there, false);
        if (onward[outside].cost < Detour && onward[goalSector].cost < paths[goalSector].cost + (owned ? 2. : 4.) * Detour)
        {
            door = { lock, outside, entrance->arrival };
            return nearest;
        }
    }
    return nullptr;
}

// The nearest room within reach which the bot has not been in yet. Without
// teammates, nobody else is going to find the way on.
int unseenRoom(Snapshot const& world, BotState const& bot, std::vector<Route> const& paths)
{
    if (!world.duke || !world.coop || !bot.unsupported || bot.shrunk || bot.discovered.size() != world.rooms.size()) return -1;
    int nearest = -1;
    double least = Unreachable;
    for (size_t i = 0; i < world.rooms.size(); ++i)
    {
        auto const& room = world.rooms[i];
        auto const& path = paths[i];
        if (bot.discovered[i] || int(i) == bot.sector || !path.first || path.activation || path.crossesSlime || path.injury
            || room.damaging || room.severeHazard || room.deepPit || room.moving) continue;
        double const cost = path.cost * (int(i) == bot.headingFor ? .7 : 1.);
        if (cost >= least) continue;
        least = cost;
        nearest = int(i);
    }
    return nearest;
}

// Every station has a switch to call the train, which tells where a ride ends.
// What is there to do at that end, or further along on other trains?
struct Outlook
{
    int known = -1; // How far along the way of the previous lives it leads.
    int rides = 0;
    bool news = false; // A room to see or a control to use for the first time.
};

Outlook rideOutlook(Snapshot const& world, BotState const& bot, Objective const& ride)
{
    struct Leg
    {
        int tag;
        vec3_t from;
        int rides;
    };
    Outlook outlook;
    std::vector<Leg> legs{ { ride.tag, ride.aim, 1 } };
    auto const boards = [](Objective const& obj) {
        return obj.gate == GateUse::CallTrain || obj.gate == GateUse::AwaitTrain || obj.gate == GateUse::Disembark; };
    for (size_t i = 0; i < legs.size() && i < 6; ++i)
    {
        auto const leg = legs[i];
        auto const station = std::find_if(world.objectives.begin(), world.objectives.end(), [&](Objective const& obj) {
            return obj.tag == leg.tag && boards(obj) && world.rooms[obj.sector].train < 0 && distance(obj.aim, leg.from) > 4500.; });
        if (station == world.objectives.end()) continue;
        BotState there = bot;
        there.sector = station->sector;
        there.pos = station->pos;
        auto const paths = routes(world, there, false);
        int const room = knownWayOn(world, there, paths);
        if (room >= 0 && bot.discovered[room] > outlook.known)
        {
            outlook.known = bot.discovered[room];
            outlook.rides = leg.rides;
        }
        for (auto const& obj : world.objectives)
        {
            if (paths[obj.sector].cost == Unreachable) continue;
            if (boards(obj))
            {
                if (std::none_of(legs.begin(), legs.end(), [&](Leg const& other) { return other.tag == obj.tag; }))
                    legs.push_back({ obj.tag, obj.aim, leg.rides + 1 });
                continue;
            }
            if (outlook.news || obj.priority == RecallPlatform
                || std::find(bot.avoidObjectives.begin(), bot.avoidObjectives.end(), obj.sprite) != bot.avoidObjectives.end()) continue;
            outlook.news = obj.task == Task::Exit || obj.task == Task::Button || obj.task == Task::Boss
                || (obj.task == Task::Card && !(obj.access & bot.accessMask))
                || (obj.task == Task::Switch && !(obj.access & ~bot.accessMask) && obj.gate != GateUse::RideTrain
                    && std::none_of(bot.usedControls.begin(), bot.usedControls.end(), [&](auto const& entry) { return entry.first == obj.tag; }));
        }
        outlook.news |= unseenRoom(world, there, paths) >= 0;
    }
    return outlook;
}

// Has a door shut behind the bot which this control opens? There is nothing else
// to do in there then, and no time to lose under water.
bool lockedInBy(Snapshot const& world, BotState const& bot, std::vector<Route> const& paths, int tag)
{
    int open = 0;
    bool shut = false;
    for (size_t i = 0; i < world.rooms.size(); ++i)
    {
        auto const& room = world.rooms[i];
        if (paths[i].cost != Unreachable || int(i) == bot.sector) ++open;
        else if (room.activatorTag == tag && !room.moving && distance(room.center, bot.pos) < 3000.) shut = true;
    }
    return bot.unsupported && shut && open <= 3;
}

Objective const* chooseObjective(Snapshot const& world, BotState const& bot, std::vector<Route> const& paths)
{
    Objective const *best = nullptr, *here = nullptr;
    double bestCost = Unreachable, hereCost = 5000.;
    bool checkedTunnels = false, needShrinker = false, revisit = false;
    bool const unseen = unseenRoom(world, bot, paths) >= 0;
    // While small, do what a grown player cannot do. The rest can wait.
    std::vector<Route> grown;
    if (bot.unsupported && bot.shrunk && bot.shrunkFor > 0)
    {
        BotState tall = bot;
        tall.shrunk = false;
        tall.shrunkFor = -1;
        grown = routes(world, tall, false);
        int const known = knownWayOn(world, bot, paths);
        revisit = known >= 0 && grown[known].cost == Unreachable;
    }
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
        if (obj.priority == RecallPlatform && !bot.outOfIdeas && !bot.aimless) continue;
        if (obj.task == Task::Card ? (obj.access & bot.accessMask) != 0 : (obj.access & ~bot.accessMask) != 0) continue;
        if (std::find(bot.avoidObjectives.begin(), bot.avoidObjectives.end(), obj.sprite) != bot.avoidObjectives.end()) continue;
        double cost = travel(paths, obj.sector, obj.pos);
        double const way = cost;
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
                // A lift sent the wrong way has to be called again. One within
                // reach may be what the bot stands on, like a flight of steps.
                bool lift = false, away = false;
                if (bot.unsupported && bot.idle && age > 8 * TickRate)
                    for (size_t i = 0; i < world.rooms.size(); ++i)
                    {
                        auto const& room = world.rooms[i];
                        if (room.activatorTag != obj.tag || room.moving || std::abs(room.floorTravel) <= JumpRise) continue;
                        lift = true;
                        away |= paths[i].cost == Unreachable;
                    }
                if (lift && !away) cost += 30000.;
                bool const lockedIn = age > 4 * TickRate && lockedInBy(world, bot, paths, obj.tag);
                if (!lockedIn && (retracing || (age < (obj.shut && bot.unsupported ? 10 * TickRate : ControlRestTicks) && !undone && !lift))) continue;
                if (!lockedIn && !undone && !lift && unseen) continue;
                if (age < 4 * ControlRestTicks && !undone) cost += 40000.;
            }
        }
        // If nothing else helps, start with those which have been tried the least.
        if (obj.priority == RecallPlatform && bot.unsupported)
            for (auto const& uses : bot.controlUses)
                if (uses.first == obj.tag) cost += 30000. * std::min(uses.second, 8);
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
        bool const train = obj.gate == GateUse::RideTrain || obj.gate == GateUse::CallTrain;
        Outlook const outlook = train && bot.unsupported && cost != Unreachable ? rideOutlook(world, bot, obj) : Outlook{};
        if (obj.gate == GateUse::RideTrain && obj.tag == bot.lastTrain && (outlook.known < 0 || bot.alighting)) continue;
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
        // Go straight back to where the previous life has ended.
        // But if it hasn't got any further since the last ride there, that isn't the way.
        bool const vain = std::any_of(bot.rides.begin(), bot.rides.end(), [&](auto const& ride) {
            return ride.first == obj.tag && int32_t(ride.second - bot.gainedAt) > 0; });
        if (outlook.known >= 0 && !vain) cost -= 60000. * outlook.known / std::max(1, bot.known) / outlook.rides;
        else if (train)
            for (auto const& ride : bot.rides)
                if (ride.first == obj.tag)
                    cost += (outlook.news ? .5 : 1.) * (60000. + 100000. * TickRate / (TickRate + double(world.tick - ride.second)));
        cost -= obj.priority;
        if (obj.task == Task::Exit || obj.task == Task::Button || obj.task == Task::Boss) cost -= 100000.;
        else if (obj.task == Task::Switch && obj.access) cost -= 80000.;
        else if (obj.task == Task::Card) cost -= bot.unsupported ? 85000. : 45000.;
        else if (obj.task == Task::Supply)
        {
            double const range = obj.priority == CrackSupply ? 32000. : obj.priority == ChargeSupply ? 60000. : 18000.;
            // Go a long way for them if there is a cracked wall to open.
            bool const far = obj.priority == CrackSupply && cost != Unreachable && cost + obj.priority > range
                && std::any_of(world.objectives.begin(), world.objectives.end(), [&](Objective const& next) {
                    return next.task == Task::Crack && next.priority && paths[next.sector].cost != Unreachable; });
            if (!bot.unsupported || bot.shrunk || (cost + obj.priority > range && !far)) continue;
            if (far) cost += obj.priority;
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
            // This is no time to meet a small boss with a pistol in hand.
            if (bot.unsupported && armed(bot, world.weaponIds[SHRINKER_WEAPON__STATIC])
                && std::any_of(bot.threats.begin(), bot.threats.end(), [&](Threat const& enemy) {
                    return enemy.miniboss && enemy.health > 0 && !enemy.shrunk && !enemy.shrinking && distance(enemy.pos, obj.pos) < 4000.; }))
                cost += 30000.;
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
                // Look everywhere else before going back to a known place.
                revisit = !needShrinker && !retracing && (!bot.unsupported || !unseen) && knownWayOn(world, bot, tunnels) >= 0;
                checkedTunnels = true;
            }
            if (!needShrinker && !revisit) continue;
            // Catch the ray near the entrance to the low passage. Crossing
            // the room after shrinking can use up most of the effect.
            double approach = Unreachable;
            for (auto const& edge : world.rooms[obj.sector].portals)
                if (edge.passage == Passage::Shrunk)
                    approach = std::min(approach, distance(edge.pos, obj.pos));
            cost += 2. * std::min(approach, 4096.) + (needShrinker || !bot.unsupported ? -45000. : 30000.);
        }
        else if (obj.task == Task::Trigger) cost -= 16000.;
        // Two of them can be about as far away. Don't go back and forth.
        // While small, there is no time at all for that.
        bool const anytime = !grown.empty() && unsigned(obj.sector) < grown.size() && grown[obj.sector].cost != Unreachable;
        if (bot.unsupported && obj.sprite >= 0 && obj.sprite == bot.lastObjective) cost -= bot.shrunk && !anytime ? 60000. : 5000.;
        if (!grown.empty() && cost != Unreachable && unsigned(obj.sector) < grown.size() && grown[obj.sector].cost == Unreachable) cost -= 45000.;
        if (cost < bestCost)
        {
            best = &obj;
            bestCost = cost;
        }
        if ((obj.task == Task::Switch || obj.task == Task::Card || obj.task == Task::Button) && way < hereCost
            && std::none_of(bot.usedControls.begin(), bot.usedControls.end(), [&](auto const& entry) { return obj.task != Task::Card && entry.first == obj.tag; }))
        {
            here = &obj;
            hereCost = way;
        }
    }
    // Once small, it is time to go. First see to what is around here, or that takes another trip.
    if (bot.unsupported && here && best && best->task == Task::Shrinker) return here;
    if (revisit && best && !grown.empty() && unsigned(best->sector) < grown.size() && grown[best->sector].cost != Unreachable) return nullptr;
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

bool dangerNearby(BotState const& bot, Threat const& enemy)
{
    return enemy.health > 0 && !enemy.dormant && !enemy.shrunk && !enemy.egg && (enemy.visible || distance(bot.pos, enemy.pos) < 7000.);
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
    bool const cornered = confinement(world, bot.sector, bot.pos) > 1000;
    if (range > (cornered ? world.ground ? 13000. : 9000. : 5500.)) return false;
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
        int const way = confinement(world, spot.first, pos);
        if (range > 5500. && (!clear || way)) continue;
        double const score = !clear ? passing - 100000.
            : std::min(gap, 14000.) - .4 * trip - (way > 1000 ? 20000. : way ? 4000. : 0.)
                // Changing course all the time gets the bot nowhere.
                + (bot.fleeing && distance(pos, bot.bossRefuge) < 1. ? 4000. : 0.);
        if (score <= best) continue;
        best = score;
        goal = pos;
        goalSector = spot.first;
    }
    return best > -Unreachable;
}

// Which way to run from a boss which comes after the player all the time? Look for
// the route which keeps the greatest distance to it on the whole way, also past it
// along a wall, and ends far from it. Returns -1 if there is none.
int evade(Snapshot const& world, BotState const& bot, Threat const& boss, vec3_t& goal)
{
    constexpr double Pace = 145., BossPace = 100., Deadly = 1500., Wide = 2800., Longest = 14000.;
    if (!world.ground || world.ground->ways.empty()) return -1;
    auto const& ground = *world.ground;
    int const cells = ground.width * ground.height;
    auto const middle = [&](int cell) {
        return vec3_t{ ground.x + (cell % ground.width) * BossGround::Cell + BossGround::Cell / 2, ground.y + (cell / ground.width) * BossGround::Cell + BossGround::Cell / 2, bot.pos.z }; };
    int start = -1;
    double nearest = 700.;
    for (int j = -1; j <= 1; ++j)
        for (int i = -1; i <= 1; ++i)
        {
            int const column = (bot.pos.x - ground.x) / BossGround::Cell + i, row = (bot.pos.y - ground.y) / BossGround::Cell + j;
            if (column < 0 || row < 0 || column >= ground.width || row >= ground.height || ground.exits[row * ground.width + column] < 0) continue;
            double const range = distance(middle(row * ground.width + column), bot.pos);
            if (range < nearest) nearest = range, start = row * ground.width + column;
        }
    if (start < 0) return -1;
    struct Label { double room, length, x, y; int from; };
    std::vector<Label> labels(cells, { -1., 0., 0., 0., -1 });
    std::vector<bool> done(cells);
    std::priority_queue<std::pair<double, int>> queue;
    labels[start] = { std::min(Wide, distance(bot.pos, boss.pos)), 0., double(boss.pos.x), double(boss.pos.y), -1 };
    queue.push({ labels[start].room, start });
    double best = -Unreachable, lasting = -Unreachable;
    int end = -1, open = -1;
    while (!queue.empty())
    {
        int const cell = queue.top().second;
        queue.pop();
        if (done[cell]) continue;
        done[cell] = true;
        auto const here = labels[cell];
        vec3_t const pos = middle(cell);
        double const gap = std::hypot(here.x - pos.x, here.y - pos.y);
        if (here.length > 1500.)
        {
            double const score = 4. * here.room + std::min(gap, 9000.) - .15 * here.length - (ground.exits[cell] > 1000 ? 5000. : ground.exits[cell] ? 1500. : 0.)
                + (bot.fleeing && distance(pos, bot.bossRefuge) < 1200. ? 1500. : 0.);
            if (score > best) best = score, end = cell;
            // The entrance of a dead end looks good as well, until the boss stands there.
            if (score > lasting && here.length > 6000. && !ground.exits[cell] && here.room > std::min(distance(bot.pos, boss.pos) - 100., 1800.)) lasting = score, open = cell;
        }
        if (here.length > Longest) continue;
        for (int d = 0; d < 8; ++d)
        {
            int const turn = (d + 1) & 3;
            if (!(ground.ways[cell] & (1 << (d & 3)))) continue;
            int next = cell + Along[d & 3] * ground.width + Across[d & 3];
            if (d >= 4)
            {
                // Zigzagging around the arena would let the boss catch up. Cut
                // the corner where nothing stands in it.
                int const beside = cell + Along[turn] * ground.width + Across[turn];
                if (!(ground.ways[cell] & (1 << turn)) || !(ground.ways[next] & (1 << turn)) || !(ground.ways[beside] & (1 << (d & 3)))) continue;
                next += Along[turn] * ground.width + Across[turn];
            }
            if (done[next]) continue;
            vec3_t const to = middle(next);
            // The boss follows wherever the player goes.
            Label label = here;
            double const run = d < 4 ? BossGround::Cell : BossGround::Cell * 1.4142;
            label.length += run;
            label.from = cell;
            double const range = std::max(1., std::hypot(to.x - here.x, to.y - here.y)), step = std::min(range, BossPace * run / Pace);
            label.x += (to.x - here.x) / range * step;
            label.y += (to.y - here.y) / range * step;
            label.room = std::min(here.room, range - step);
            // Getting away from it is all right, no matter how close it is right now.
            if (label.room < Deadly && std::hypot(to.x - boss.pos.x, to.y - boss.pos.y) < distance(bot.pos, boss.pos) + 100.) continue;
            if (label.room <= labels[next].room + (label.length < labels[next].length ? -1. : 1.)) continue;
            labels[next] = label;
            queue.push({ label.room - .01 * label.length, next });
        }
    }
    if (open >= 0) end = open;
    if (end < 0) return -1;
    goal = middle(end);
    // Head for a point a little further along the way.
    std::vector<int> way;
    for (int cell = end; cell >= 0; cell = labels[cell].from) way.push_back(cell);
    int const ahead = std::max(0, int(way.size()) - 1 - 3);
    return direction(bot.pos, middle(way[ahead]));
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
        if (confinement(world, sect, end) > confinement(world, bot.sector, bot.pos) + 800) score -= 2500.;
        if (validSector(sect) && world.rooms[sect].damaging) score -= 3000.;
        else if (world.rooms[bot.sector].damaging) score += 3000. - run; // The shortest way off it.
        if (score > best) best = score, chosen = i * 2048 / Directions;
    }
    return chosen;
}

// Would a player starting to run now get from one point to another without
// being touched by the blades? Staying put for a while is a run to nowhere.
bool betweenBlades(Carousel const& carousel, vec3_t from, vec3_t const& to, vec3_t const& drift, int ticks, double clearance = 235., int start = 0)
{
    constexpr double Friction = .8123, RunSpeed = 150.;
    double const length = distance(from, to);
    double const x = length > 1. ? (double(to.x) - from.x) / length : 0., y = length > 1. ? (double(to.y) - from.y) / length : 0.;
    if (length > 1. && std::any_of(carousel.walls.begin(), carousel.walls.end(), [&](Carousel::Side const& line) {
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
            int const back = normalizeAngle(-blade.turn * (tick + start));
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
    // The edge of a pedestal is no wall to someone who gets down from there, or up.
    Carousel open = *carousel;
    open.walls.erase(std::remove_if(open.walls.begin(), open.walls.end(), [&](Carousel::Side const& side) {
        return side.beyond >= 0 && (side.beyond == bot.sector || side.beyond == exit->destination); }), open.walls.end());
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
    // The blades come round again and again. What doesn't work from one place
    // during a whole turn never will. Find out where and when it does.
    double tight = 235.;
    if (!inside && !betweenBlades(open, bot.pos, exit->arrival, bot.drift, 0))
    {
        constexpr int Longest = 512, Step = 4;
        std::vector<vec3_t> spots{ back };
        for (auto const& entry : world.rooms[bot.sector].portals)
        {
            if (entry.passage != Passage::Walk || entry.destination != edge.destination) continue;
            double const width = std::hypot(double(entry.span.x), double(entry.span.y));
            for (double along : { -1., -.5, 0., .5, 1. })
            {
                double const reach = along * std::max(0., width - 170.) / std::max(1., width);
                vec3_t const pos{ entry.seam.x + int(entry.span.x * reach), entry.seam.y + int(entry.span.y * reach), bot.pos.z };
                double const trip = std::max(1., distance(pos, exit->arrival));
                spots.push_back({ pos.x + int((double(pos.x) - exit->arrival.x) * 260. / trip), pos.y + int((double(pos.y) - exit->arrival.y) * 260. / trip), pos.z });
            }
        }
        int soonest = INT32_MAX;
        for (double clearance : { 235., 205., 180. })
        {
            for (auto const& spot : spots)
            {
                double const walk = distance(bot.pos, spot);
                for (int start = (walk < 40. ? 0 : 6 + int(walk / 90.)); start < std::min(soonest, Longest); start += Step)
                {
                    if (!betweenBlades(open, spot, exit->arrival, {}, 0, clearance, start)) continue;
                    soonest = start;
                    back = spot;
                    tight = clearance;
                    break;
                }
            }
            if (soonest != INT32_MAX) break;
        }
        // Whoever starts there won't stand on that spot exactly.
        if (soonest != INT32_MAX) tight = std::max(172., tight - 10.);
    }
    // Being caught in the middle is worse than taking a small risk.
    if ((inside || distance(bot.pos, back) < 160.) && betweenBlades(open, bot.pos, exit->arrival, bot.drift, 0, tight))
    {
        plan.approach = exit->arrival;
        plan.jump = inside && exit->rise > bot.step && bot.grounded && distance(bot.pos, exit->arrival) < 700.;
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

// The middle of a wide opening can be far out of the way. Cross it where the
// straight line to the next stop does.
vec3_t straightThrough(Snapshot const& world, BotState const& bot, Portal const& edge, vec3_t const& next)
{
    constexpr double Margin = 300.;
    auto const& beyond = world.rooms[edge.destination];
    double const sx = edge.span.x, sy = edge.span.y, half = std::hypot(sx, sy);
    if (half < 500. || edge.passage != Passage::Walk || std::abs(edge.rise) > bot.step || edge.blocker >= 0 || edge.controlTag || edge.narrow || edge.moving
        || edge.walkway >= 0 || edge.hop || edge.crawl || edge.lowEntry || edge.pool >= 0 || bot.stuck >= 3 || !bot.grounded || bot.surfaceWater || bot.underwater
        || beyond.damaging || beyond.severeHazard || beyond.moving || beyond.hazardRim || beyond.deepPit || world.rooms[bot.sector].damaging
        || world.rooms[bot.sector].hazardRim) return edge.pos;
    double const dx = double(next.x) - bot.pos.x, dy = double(next.y) - bot.pos.y;
    double const x = double(edge.pos.x) - bot.pos.x, y = double(edge.pos.y) - bot.pos.y, slope = dx * sy - dy * sx;
    // Next to the opening, on the far side of it, or along it?
    double const at = std::abs(slope) < 1. ? 0. : clamp((x * dy - y * dx) / slope, -1. + Margin / half, 1. - Margin / half);
    vec3_t const spot{ edge.pos.x + int(sx * at), edge.pos.y + int(sy * at), edge.pos.z };
    return clearWalk(bot, bot.pos, spot, true) ? spot : edge.pos;
}

// The next few doorways on the way to a room.
void lookAhead(std::vector<Route> const& paths, BotState const& bot, int goalSector, Plan& plan)
{
    std::vector<vec3_t> legs;
    for (int room = goalSector; size_t(room) < paths.size() && room != bot.sector && paths[room].first && legs.size() < paths.size(); room = paths[room].previous)
        legs.push_back(paths[room].arrival);
    plan.wayLength = 0;
    while (!legs.empty() && plan.wayLength < int(plan.way.size()))
    {
        plan.way[plan.wayLength++] = legs.back();
        legs.pop_back();
    }
}

Plan decideBot(Snapshot const& world, int slot, std::vector<bool> const& claimedPickups)
{
    auto const& bot = world.players[slot];
    Plan plan;
    plan.token = bot.token;
    plan.tick = world.tick;
    plan.doorstep = bot.doorstep;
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
    // But don't walk into the fire of a battlelord on it either.
    bool const underPressure = world.coop && ((bot.holdout.active && !bot.holdout.reached) || (bot.duel.active && !bot.duel.stepOut));
    if (bot.crossing >= 0 && int32_t(bot.crossingUntil - world.tick) > 0 && !underPressure)
        for (auto const& edge : room.portals)
            if (edge.walkway >= 0 && edge.destination == bot.crossing && followWalkway(world, bot, edge, plan))
            {
                plan.crossingUntil = bot.crossingUntil;
                return plan;
            }
    // The time runs out wherever the players are, so don't stay with those who shoot.
    bool const outlasting = bot.unsupported && bot.exitIn > 40 && !bot.shrunk && !bot.underwater
        && std::any_of(bot.threats.begin(), bot.threats.end(), [&](Threat const& enemy) { return dangerNearby(bot, enemy); });
    if (bot.exiting && !outlasting)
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
    Entrances ways;
    auto const directPaths = routes(world, bot, escaping, {}, world.duke && world.coop && bot.unsupported ? &ways : nullptr);
    auto const finishing = [&](Objective const& obj) {
        return (obj.gate == GateUse::RaiseExit || obj.gate == GateUse::AwaitExit
                || (obj.task == Task::Button && world.rooms[obj.sector].floorTravel))
            && travel(directPaths, obj.sector, obj.pos) < 8000.;
    };
    vec3_t refuge{};
    int refugeSector = -1; // Where to run from a boss closing in.
    if (outlasting)
    {
        double best = -Unreachable;
        for (size_t n = 0; n < directPaths.size(); ++n)
        {
            auto const& path = directPaths[n];
            if (!path.first || path.cost > 14000. || path.activation || path.crossesSlime || path.injury || world.rooms[n].damaging || world.rooms[n].severeHazard
                || world.rooms[n].water || path.first->passage == Passage::Door) continue;
            double gap = 9000., passing = 3000.;
            for (auto const& enemy : bot.threats)
            {
                if (!dangerNearby(bot, enemy)) continue;
                gap = std::min(gap, distance(enemy.pos, path.arrival));
                if (distance(bot.pos, path.first->pos) > 100.) passing = std::min(passing, segmentDistance(bot.pos, path.first->pos, enemy.pos.x, enemy.pos.y));
            }
            double const score = gap + passing - .2 * path.cost + (bot.fleeing && distance(path.arrival, bot.bossRefuge) < 1. ? 2500. : 0.);
            if (score <= best) continue;
            best = score;
            refuge = path.arrival;
            refugeSector = int(n);
        }
        plan.fleeing = refugeSector >= 0;
        plan.refuge = refuge;
    }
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
            // Come down first. There is nowhere to run to while flying.
            if (bot.jetpack && !bot.windingUp && !room.severeHazard)
            {
                plan.climb = 0;
                plan.toggleJetpack = true;
            }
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
    if (bot.barricade.sprite >= 0 && !leavingDanger && bot.grounded && !bot.shrunk && !bot.holdout.active && !bot.duel.active && std::none_of(bot.threats.begin(), bot.threats.end(),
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
    int const arms = soloBoss && !leavingDanger ? bossArms(world, bot, directPaths) : -1;
    // A battlelord does a lot more harm than a few steps through slime.
    bool const retreating = bot.holdout.active && bot.holdout.distant && !bot.holdout.reached && !room.severeHazard;
    bool const diving = bot.depths >= 0 && directPaths[bot.depths].cost != Unreachable && !room.severeHazard;
    if (diving)
    {
        refuge = bot.depthsPos;
        refugeSector = bot.depths;
    }
    if (world.coop && (!leavingDanger || hotFloor || retreating) && !bot.shrunk && !bot.shielded)
    {
        for (auto const& enemy : bot.threats)
        {
            if (!enemy.boss || diving) continue;
            if (arms >= 0 || (needRockets && !enemy.visible)) break;
            // Wait for a boss which is on its way up. One standing below or
            // behind a ledge has to be reached first.
            if (bot.unsupported && !enemy.visible && !world.rooms[enemy.sector].moving) break;
            // Nobody else can win this fight. Break off to recover in time.
            if (bot.unsupported && bot.health < 45 && std::any_of(world.pickups.begin(), world.pickups.end(), [&](Pickup const& pickup) {
                    double const trip = travel(directPaths, pickup.sector, pickup.pos);
                    return pickup.available && !avoidingPickup(bot, pickup.sprite) && recoveryPickup(pickup)
                        && trip < 12000. && !cutOff(world, bot, pickup.sector, pickup.pos, trip);
                })) break;
            // Keep moving across the boss's line of fire. Give splash weapons
            // room to work and close back in before losing sight of it.
            int const side = (slot + world.tick / 48) & 1 ? -1 : 1;
            double const range = distance(bot.pos, enemy.pos);
            double const standOff = bot.unsupported ? 9000. : 10000.;
            int const strafe = range < standOff ? 736 : range > standOff + 3000. ? 320 : 512;
            // Don't get driven into a dead end either.
            double const back = 1500. / std::max(1., range);
            vec3_t const behind{ bot.pos.x + int((double(bot.pos.x) - enemy.pos.x) * back), bot.pos.y + int((double(bot.pos.y) - enemy.pos.y) * back), bot.pos.z };
            bool const cornered = bot.unsupported && world.ground && (confinement(world, bot.sector, bot.pos) > 0 || world.ground->at(behind) > 0);
            if (bot.unsupported && world.duke && world.ground && range < (cornered ? 9000. : 5000.))
            {
                int const way = evade(world, bot, enemy, refuge);
                if (way >= 0)
                {
                    plan.fleeing = true;
                    plan.refuge = refuge;
                    plan.look = direction(bot.pos, enemy.pos);
                    plan.move = movement(world, bot, way, false, -1, false, true);
                    coopCombat(world, bot, plan);
                    return plan;
                }
            }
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
        bool const clearPath = !(outlasting && refugeSector >= 0) && (!bot.bossFight || (bot.scavengeForBoss && !bot.bossNearby));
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
                        && (enemy.visible || distance(victim.pos, enemy.pos) < (bot.duel.active ? 9000. : 7000.)); });
            };
            Threat const* prey = nullptr;
            for (auto const& enemy : bot.threats)
                if (!enemy.miniboss && (enemy.shrunk || enemy.shrinking) && (distance(bot.pos, enemy.pos) < 1000. || !guarded(enemy)) && enemy.visible && std::abs(int64_t(enemy.pos.z) - bot.pos.z) < LongDrop
                    && distance(bot.pos, enemy.pos) < 6000.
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
            // A pistol won't stop someone who takes dozens of bullets. Shoot on the
            // run to a better weapon instead of trading shots.
            bool const hopeless = world.duke && !armed(bot, world.weaponIds[SHOTGUN_WEAPON__STATIC]) && !armed(bot, world.weaponIds[CHAINGUN_WEAPON__STATIC])
                && !armed(bot, world.weaponIds[RPG_WEAPON__STATIC]) && !armed(bot, world.weaponIds[DEVISTATOR_WEAPON__STATIC])
                && !armed(bot, world.weaponIds[SHRINKER_WEAPON__STATIC]) && !armed(bot, world.weaponIds[FREEZE_WEAPON__STATIC])
                && std::any_of(bot.threats.begin(), bot.threats.end(), [&](Threat const& enemy) {
                    return (enemy.miniboss || enemy.commander) && enemy.visible && enemy.health > 100 && !enemy.shrunk && !enemy.shrinking; })
                && std::any_of(world.pickups.begin(), world.pickups.end(), [&](Pickup const& pickup) {
                    return pickup.available && pickup.kind == PickupKind::Weapon && pickup.kindIndex != PISTOL_WEAPON__STATIC
                        && !avoidingPickup(bot, pickup.sprite) && travel(directPaths, pickup.sector, pickup.pos) < 25000.
                        // Not if the way there leads past them.
                        && std::none_of(bot.threats.begin(), bot.threats.end(), [&](Threat const& enemy) {
                            return enemy.miniboss && enemy.visible && !enemy.shrunk
                                && distance(enemy.pos, pickup.pos) < travel(directPaths, pickup.sector, pickup.pos) + 1500.; }); });
            // Out of their sight is the time to look after the wounds.
            Objective const here{ bot.pos, bot.pos, bot.sector, -1, 0, 0, Task::Exit };
            bool const mend = bot.health < 50 && (bot.duel.active ? bot.duel.hidden : bot.holdout.active)
                // But stay in cover as long as a battlelord fires at it.
                && std::none_of(bot.threats.begin(), bot.threats.end(), [&](Threat const& enemy) {
                    return enemy.visible || ((enemy.miniboss || enemy.commander) && enemy.firing && distance(bot.pos, enemy.pos) < 16000.); })
                && restock(world, bot, here, directPaths, false) >= 0;
            // Take some steps back from a battlelord overhead, to where he can be aimed at.
            // But not from one who is still coming down, while the bot is on its way out of there.
            Threat const* lord = bot.arriving && bot.holdout.active && !bot.holdout.reached ? nullptr : lordOverhead(bot);
            if (lord)
            {
                int const way = movement(world, bot, direction(lord->pos, bot.pos), false, -1);
                auto const& probe = bot.probes[(way * Directions / 2048) % Directions];
                if (probe.sector >= 0 && distance(probe.pos, lord->pos) > distance(bot.pos, lord->pos) + 64.)
                {
                    fight.move = way;
                    fight.withdrawing = true;
                    if (fight.look < 0) fight.look = direction(bot.pos, lord->pos);
                    if (fight.targetId < 0 && armed(bot, world.weaponIds[SHRINKER_WEAPON__STATIC])) fight.weapon = world.weaponIds[SHRINKER_WEAPON__STATIC];
                    fight.portal = fight.objective = fight.pickupSprite = -1;
                    return fight;
                }
            }
            if (bot.duel.active && (bot.duel.sniping || (!hopeless && !mend)) && !std::any_of(world.objectives.begin(), world.objectives.end(), finishing))
            {
                auto const& duel = bot.duel;
                fight.hiding = true;
                if (fight.look < 0) fight.look = duel.hidden && duel.look >= 0 ? direction(bot.pos, duel.corner) : duel.look;
                if (duel.hidden && duel.look >= 0 && distance(bot.pos, duel.corner) < 600.) fight.look = duel.look;
                fight.approach = duel.advance ? duel.corner : !duel.hidden || duel.deeper ? duel.cover : duel.stepOut ? duel.corner : bot.pos;
                if (duel.sniping)
                {
                    fight.look = duel.look;
                    fight.approach = duel.stand;
                }
                fight.precise = duel.sniping ? true : duel.advance ? false : duel.hidden && !duel.deeper ? !duel.stepOut : distance(bot.pos, duel.cover) < 200.;
                fight.move = direction(bot.pos, fight.approach);
                fight.portal = fight.objective = fight.pickupSprite = -1;
                return fight;
            }
            if (bot.holdout.active && !hopeless && !mend && !std::any_of(world.objectives.begin(), world.objectives.end(), finishing))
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
            if (bot.peek.sector >= 0 && !mend)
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
            // If the only way to anything better leads past him, a fight from afar is the lesser evil.
            auto const better = [&](bool reachable) {
                return std::any_of(world.pickups.begin(), world.pickups.end(), [&](Pickup const& item) {
                    return item.available && item.kind == PickupKind::Weapon && item.kindIndex != TRIPBOMB_WEAPON__STATIC && item.kindIndex != PISTOL_WEAPON__STATIC
                        && directPaths[item.sector].cost != Unreachable && pickupValue(world, bot, item, false) > 0.f && (!reachable || !leadsPastLord(bot, item, directPaths)); }); };
            bool const outgunned = hopeless || (bot.outgunned && std::any_of(bot.threats.begin(), bot.threats.end(), [&](Threat const& enemy) {
                    return enemy.id == fight.targetId && enemy.miniboss; }) && (better(true) || !better(false)))
                || (fight.weaponKind == PISTOL_WEAPON__STATIC
                && std::count_if(bot.threats.begin(), bot.threats.end(), [](Threat const& threat) {
                    return threat.visible && threat.health > 75;
                }) >= 2 && std::any_of(world.pickups.begin(), world.pickups.end(), [&](Pickup const& pickup) {
                    return pickup.available && pickup.kind == PickupKind::Weapon && pickup.kindIndex != PISTOL_WEAPON__STATIC
                        && std::abs(int64_t(pickup.pos.z) - bot.pos.z) < LongDrop && distance(bot.pos, pickup.pos) < 7500.;
                }));
            bool const nearExit = std::any_of(world.objectives.begin(), world.objectives.end(), [&](Objective const& obj) {
                return finishing(obj) || (obj.task == Task::Button && directPaths[obj.sector].cost != Unreachable
                    && std::abs(int64_t(obj.pos.z) - bot.pos.z) < LongDrop && distance(bot.pos, obj.pos) < 4200.);
            });
            if (!nearExit && !outgunned && !mend && fight.weapon >= 0 && fight.weaponKind != KNEE_WEAPON__STATIC)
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
                    // A drone is slower than a player who runs away from it.
                    int const strafe = enemy.drone && range < 4500. ? 1024 : range < standOff ? 768 : 512;
                    bool const hide = bot.reloading && bot.canHide && range > 1500.;
                    fight.hiding = hide;
                    fight.dodging = !hide;
                    fight.move = movement(world, bot, normalizeAngle(fight.look + side * strafe), false, -1, hide);
                    if (!hide && bot.probes[fight.move * Directions / 2048].losesTarget)
                    {
                        // Something next to the bot is in the way of its rockets.
                        // They can only be used from elsewhere.
                        if (enemy.miniboss && bot.launchBlocked && explosiveSpeed(fight.weaponKind))
                        {
                            fight.move = -1;
                            for (int turn : { 512, 768, 256, 1024, 0 })
                                for (int way : { side, -side })
                                {
                                    int const move = movement(world, bot, normalizeAngle(fight.look + way * turn), false, -1);
                                    if (fight.move < 0 && !bot.probes[move * Directions / 2048].losesTarget) fight.move = move;
                                }
                            if (fight.move < 0) break;
                        }
                        else
                        {
                            fight.precise = true;
                            fight.approach = bot.pos;
                        }
                    }
                    fight.jump = approachingWire(world, bot, fight.move, 0.);
                    return fight;
                }
            }
        }
    }
    // An inset corner can lie across a coplanar sector seam. Follow the
    // turn through that seam instead of immediately aiming back at its midpoint.
    // In a fight, a long way around the corner is just more time as a target.
    bool const watched = bot.unsupported && std::any_of(bot.threats.begin(), bot.threats.end(), [](Threat const& enemy) {
        return enemy.visible && enemy.health > 0 && !enemy.shrunk; });
    if (bot.turn.sector >= 0 && !escaping && !(watched && !bot.turn.rounded && distance(bot.pos, bot.turn.first) >= 2 * ProbeDistance))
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
        // Alone there is nothing to gain from hunting enemies elsewhere, nor
        // from running around right below a gun high up on the ceiling.
        if (bot.unsupported && (!threat.visible || 8. * std::abs(double(threat.pos.z) - bot.pos.z) > 1500. * (HORIZ_MAX - 100))) continue;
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
        // Nobody gets away with picking up something at the feet of a battlelord.
        if (bot.outgunned && leadsPastLord(bot, pickup, paths)) continue;
        float value = pickup.available ? pickupValue(world, bot, pickup, hasGoodWeapon) : 0.f;
        if (value <= 0) continue;
        // Don't interrupt an escape or double back through a duct for ammo.
        // Items directly in the bot's path are still collected on the way.
        auto const* first = paths[pickup.sector].first;
        if (!recoveryPickup(pickup) && (bot.duct.retreat || (first && first->destination == bot.enteredFrom
            && world.rooms[first->destination].crawlspace && world.tick - bot.enteredAt < 2 * TickRate))) continue;
        double const trip = travel(paths, pickup.sector, pickup.pos);
        if (soloBoss && cutOff(world, bot, pickup.sector, pickup.pos, trip)) continue;
        double score = value / (1. + trip / 2600.) * (claimedPickups[i] && trip > 1200. ? .6 : 1.);
        if (bot.unsupported && bot.health < 50 && recoveryPickup(pickup)) score *= 2.;
        // Stock up before a boss fight or when fighting without support.
        // A loaded pistol may only last through the next enemy.
        // Don't change plans halfway across harmful ground.
        bool const fetching = bot.unsupported && !room.severeHazard && pickup.sprite == bot.fetching;
        if ((world.bossEncounter || bot.unsupported) && (!escaping || fetching) && score > supplyScore && directPaths[pickup.sector].cost != Unreachable)
        {
            bool const shrinker = bot.unsupported && world.duke && world.coop && !soloBoss && pickup.kindIndex == SHRINKER_WEAPON__STATIC
                && bot.ammo[world.weaponIds[SHRINKER_WEAPON__STATIC]] < world.commanders + 2 * world.miniBosses;
            bool const gun = (pickup.kind == PickupKind::Weapon || pickup.kind == PickupKind::Ammo)
                && (pickup.kindIndex == SHOTGUN_WEAPON__STATIC || pickup.kindIndex == CHAINGUN_WEAPON__STATIC
                    || pickup.kindIndex == RPG_WEAPON__STATIC || pickup.kindIndex == DEVISTATOR_WEAPON__STATIC
                    || pickup.kindIndex == PISTOL_WEAPON__STATIC || shrinker);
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
            if (shrinker) gunRange = std::max(gunRange, pickup.kind == PickupKind::Weapon ? 25000. : 12000.);
            // The worse the injury, the longer the way back to a known medkit
            // is worth it. Nobody else can win the next fight.
            double const injury = bot.unsupported && pickup.kind != PickupKind::Armor ? std::max(0, 70 - bot.health) * 400. : 0.;
            double const recoveryRange = pickup.sprite == bot.cure ? Unreachable : (bot.unsupported && !soloBoss ? 3800. : 2800.) + injury;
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
    bool hurry = false; // Before the door shuts again.
    bool catchingUp = false;
    if (world.coop && !approachAlly && !stompTarget && refugeSector < 0 && (!room.severeHazard || canEscapePit))
    {
        objective = chooseObjective(world, bot, directPaths);
        if (auto const* key = supplyLock(world, bot, objective, directPaths, plan.doorstep, hurry)) objective = key;
        if (arms >= 0 && !hurry) supply = arms;
        // Nothing lying around is worth getting stranded for.
        else if (world.duke && bot.unsupported && objective && supply >= 0 && world.pickups[supply].sector != bot.sector)
        {
            BotState there = bot;
            there.sector = world.pickups[supply].sector;
            there.pos = world.pickups[supply].pos;
            if (routes(world, there, false)[objective->sector].cost == Unreachable) supply = -1;
        }
        // A boss may still be below the floor as the fight starts. Use
        // this window to collect rockets before circling it.
        if (needRockets && arms < 0 && objective && objective->task == Task::Boss && distance(bot.pos, objective->pos) < 19000.)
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
        bool const dry = (!bot.surfaceWater && !bot.underwater) || bot.fetching >= 0 || bot.spring >= 0;
        // Nor for the sight of an ordinary enemy once a trip has begun.
        bool const undisturbed = !hurry && std::none_of(bot.threats.begin(), bot.threats.end(), [&](Threat const& enemy) {
            return enemy.visible && !(bot.outgunned && enemy.miniboss) && (bot.fetching < 0 || enemy.miniboss || enemy.boss); });
        // Half dead, the bot won't live long on the next level. No enemy is
        // reason enough to leave as long as there is something to be done about it.
        bool const weak = world.duke && bot.unsupported && !bot.bossFight && bot.health * 2 < bot.maxHealth && !bot.inventory[GET_FIRSTAID];
        if (supply < 0 && objective && (objective->task == Task::Exit || objective->task == Task::Button || finishing(*objective))
            && (undisturbed || (weak && !hurry)))
        {
            supply = restock(world, bot, *objective, directPaths, true);
            plan.restocking = supply >= 0;
            plan.mending = weak && supply >= 0 && (world.pickups[supply].kind == PickupKind::Health || world.pickups[supply].kind == PickupKind::Inventory);
            if (weak && supply < 0 && bot.mending)
            {
                // A door on the way may just be on the move.
                coopCombat(world, bot, plan);
                return plan;
            }
        }
        else if (supply < 0 && objective && !committed && !bot.bossFight && dry && undisturbed)
            supply = restock(world, bot, *objective, directPaths, false);
        else if (supply < 0 && !objective && bot.unsupported && !bot.bossFight && dry && undisturbed)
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
        if (!committed && supply < 0 && bot.unsupported && !bot.bossFight && dry && undisturbed)
        {
            bool const leaving = objective && (objective->task == Task::Exit || objective->task == Task::Button || finishing(*objective));
            int const spring = chooseSpring(world, bot, objective ? objective->sector : bot.sector, directPaths, leaving);
            if (spring >= 0)
            {
                auto const& water = world.springs[spring];
                plan.spring = water.sprite;
                plan.pickup = plan.pickupSprite = -1;
                goal = water.pos;
                goalSector = water.sector;
                hasGoal = true;
                opponent = nullptr;
                objective = nullptr;
                if (distance(bot.pos, goal) < 200.)
                {
                    plan.look = direction(bot.pos, water.aim);
                    plan.move = direction(bot.pos, goal);
                    plan.precise = plan.waitingForTransport = true;
                    plan.approach = goal;
                    if (water.running) plan.drinking = true;
                    else
                    {
                        plan.blocker = water.sprite;
                        plan.weapon = clearingWeapon(world, bot);
                    }
                    return plan;
                }
            }
        }
        // Supplies far off the way can wait until the bot has caught up.
        int const wayOn = objective || plan.spring >= 0 ? -1 : knownWayOn(world, bot, directPaths);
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
        if (hurry && !committed && !bot.shrunk)
        {
            goalSector = plan.doorstep.sector;
            goal = plan.doorstep.pos;
            plan.pickup = plan.pickupSprite = -1;
            opponent = nullptr;
            objective = nullptr;
            hasGoal = catchingUp = true;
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
    bool const useDucts = !objective && !catchingUp && plan.spring < 0 && !world.ducts.empty() && !escaping && !stompTarget && !approachAlly && refugeSector < 0;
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
    if (unsigned(bot.runTo) < world.rooms.size() && paths[bot.runTo].first)
    {
        goalSector = bot.runTo;
        goal = world.rooms[goalSector].center;
        hasGoal = true;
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
        int const unseen = unseenRoom(world, bot, paths);
        if (unseen >= 0)
        {
            goalSector = plan.exploring = unseen;
            goal = world.rooms[unseen].center;
            plan.nearGoal = paths[unseen].cost < 6000.;
            hasGoal = true;
        }
        for (auto const& pickup : world.pickups)
        {
            if (plan.exploring >= 0) break;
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
                    || destination.platform || destination.crawlspace || (destination.low && bot.unsupported) || paths[index].activation) continue;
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
        // A pickup down there also takes the way back.
        double const errand = trip * 2. + (surface >= 0 ? directPaths[surface].cost : 0.) + 1000.;
        bool const greedy = hasGoal && plan.pickup >= 0 && validSector(goalSector) && world.rooms[goalSector].water
            && errand > breath && errand < 380. * SwimSpeed;
        if (surface >= 0 && (greedy || (directPaths[surface].cost + 1000. > breath && trip > breath && trip > directPaths[surface].cost * 1.2)))
        {
            if (greedy) plan.pickup = plan.pickupSprite = -1;
            objective = nullptr;
            goalSector = surface;
            goal = world.rooms[surface].center;
            hasGoal = true;
        }
    }

    // Get out of a low passage before growing back, whatever else there is to do.
    if (bot.unsupported && bot.shrunk && room.low)
    {
        Portal const* exit = nullptr;
        double const way = escapeRange(world, bot, &exit);
        if (exit && way + 25. * ShrunkPace > bot.shrunkFor * ShrunkPace)
        {
            // Follow the passage as far as it is straight on from there.
            objective = nullptr;
            goalSector = exit->destination;
            goal = exit->arrival;
            hasGoal = true;
        }
    }
    // Small as it is, the bot is helpless. Clear the area before stepping into the
    // ray, or whoever is still around may be waiting at the end of the passage.
    if (bot.unsupported && !bot.shrunk && objective && objective->task == Task::Shrinker)
    {
        double least = 5000.;
        Threat const* prey = nullptr;
        for (auto const& enemy : bot.threats)
        {
            if (enemy.protectedTarget || enemy.boss || enemy.health <= 0 || unsigned(enemy.sector) >= directPaths.size()
                || directPaths[enemy.sector].cost == Unreachable || distance(bot.pos, enemy.pos) > 4000.
                || std::find(bot.spared.begin(), bot.spared.end(), enemy.id) != bot.spared.end()) continue;
            double const way = enemy.sector == bot.sector ? distance(bot.pos, enemy.pos) : travel(directPaths, enemy.sector, enemy.pos);
            if (way < least) least = way, prey = &enemy;
        }
        if (prey && firepower(world, bot) > 60.)
        {
            plan.hunting = prey->id;
            objective = nullptr;
            goalSector = prey->sector;
            goal = prey->pos;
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
            // First things first. There is no time for that during a fight.
            if (bot.unsupported && !bot.thrown && std::any_of(bot.threats.begin(), bot.threats.end(), [&](Threat const& t) {
                    return t.visible && !t.shrunk && t.health > 0 && distance(t.pos, bot.pos) < ThrowDuel; }))
            {
                plan.look = direction(bot.pos, objective->aim);
                coopCombat(world, bot, plan);
                if (plan.targetId >= 0) return plan;
            }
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
        if (!ductExit && !control && edge && !ways.empty()) edge = bestWay(paths[goalSector], ways[goalSector], goal).first;
        if (world.duke && world.coop && bot.unsupported && !ductExit) lookAhead(control ? directPaths : paths, bot, control ? control->sector : goalSector, plan);
        if (bot.unsupported && !world.carousels.empty() && edge && passCarousel(world, bot, *edge, control ? control->sector : goalSector, plan))
        {
            coopCombat(world, bot, plan);
            return plan;
        }
        auto const* call = control ? directPaths[control->sector].recessedEntry : paths[goalSector].recessedEntry;
        bool climbing = false; // Into a low opening above the floor.
        if (call && !ductExit && call->passage == Passage::Walk && edge && distance(bot.pos, edge->pos) < 720.)
        {
            climbing = bot.unsupported && edge->passage == Passage::Walk && edge->rise > bot.step && edge->blocker < 0;
            edge = call;
        }
        vec3_t waypoint = edge ? edge->pos : control ? control->pos : goal;
        if (bot.unsupported && (room.turn != 0. || room.hub > 0.) && (!edge || edge->passage == Passage::Walk) && bot.grounded
            && distance(bot.pos, waypoint) > (room.turn != 0. ? 700. : 1500.))
        {
            plan.portal = edge ? edge->id : -1;
            plan.move = plan.look = movement(world, bot, ringCourse(room, bot.pos, waypoint), false, -1);
            coopCombat(world, bot, plan);
            return plan;
        }
        if (edge && bot.unsupported && world.duke && plan.wayLength > 0) waypoint = straightThrough(world, bot, *edge, plan.wayLength > 1 ? plan.way[1] : control ? control->pos : goal);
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
            // The best place to open it from may lie in the next room.
            bool const started = bot.innerDoor == door.leaf;
            if ((door.room != bot.sector && !started) || bot.shrunk) continue;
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
            if (!started && !crosses(bot.pos, bend) && (distance(bot.pos, b) > 900. || !crosses(bend, waypoint))) continue;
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
            plan.doorSector = plan.innerDoor = door.leaf;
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
        // The place to leap from can be a narrow ledge behind the next opening.
        // Whoever arrives there running goes straight over the edge.
        if (bot.unsupported && world.duke && edge && edge->passage == Passage::Walk && std::abs(edge->rise) <= bot.step
            && bot.grounded && !bot.jetpack && !bot.shrunk && range < 700.)
        {
            auto const& route = control ? directPaths : paths;
            int beyond = -1, at = control ? control->sector : goalSector;
            for (int steps = 0; at >= 0 && at != edge->destination && steps < 1024; ++steps) beyond = at, at = route[at].previous;
            auto const& ways = world.rooms[edge->destination].portals;
            if (at == edge->destination && beyond >= 0 && std::none_of(ways.begin(), ways.end(), [&](Portal const& way) {
                    return way.destination == beyond && way.passage == Passage::Walk && way.rise <= JumpRise; }))
                for (auto const& way : ways)
                {
                    if (way.destination != beyond || (way.passage != Passage::Leap && way.passage != Passage::LedgeJump)
                        || distance(way.pos, edge->pos) > 700.) continue;
                    plan.portal = edge->id;
                    plan.walkFrom = bot.sector;
                    plan.walkTo = edge->destination;
                    plan.precise = true;
                    plan.approach = way.pos;
                    plan.move = plan.look = direction(bot.pos, way.pos);
                    coopCombat(world, bot, plan);
                    return plan;
                }
        }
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
        bool const airborne = bot.unsupported && bot.jetpack && !room.deepPit;
        if (airborne && room.concave && range > 164.)
        {
            vec3_t around = waypoint;
            CornerTurn turn;
            if (nextBend(bot, edge, waypoint, around, turn)) desired = direction(bot.pos, around);
        }
        // A supply can be close in XY while lying on the far side of a
        // raised island or partition inside the same Build sector.
        int const pistol = world.weaponIds[PISTOL_WEAPON__STATIC];
        bool const resupply = bot.scavengeForBoss || usableAmmo(bot, pistol) < bot.maxAmmo[pistol] * 3 / 4
            || (usableAmmo(bot, world.weaponIds[SHOTGUN_WEAPON__STATIC]) < 4 && bot.health < bot.maxHealth);
        bool const localBossSupply = soloBoss && resupply && plan.pickup >= 0
            && !edge && !control && room.concave && range > 164.;
        bool const seekWeapon = supply >= 0 && supply == plan.pickup && range < 8 * ProbeDistance && distance(bot.pos, goal) < 4000. && (world.pickups[plan.pickup].kind == PickupKind::Weapon
            || world.pickups[plan.pickup].kind == PickupKind::Ammo);
        bool const blockedApproach = bot.unsupported && bot.footing && room.concave && edge && edge->passage == Passage::Walk
            && edge->blocker < 0 && edge->rise <= bot.step
            && (seekWeapon || (objective && ((objective->task == Task::Card && !objective->tag) || objective->task == Task::Button || objective->task == Task::Exit
                || (objective->task == Task::Switch && (distance(bot.pos, goal) < 2200.
                    || (objective->access && std::abs(int64_t(goal.z) - bot.pos.z) < LongDrop))))))
            && !clearWalk(bot, bot.pos, waypoint, true, seekWeapon && !bot.cliff);
        // Finish going around a corner even if the reason above lapses on the way.
        bool const turning = bot.unsupported && bot.footing && room.concave && edge && edge->passage == Passage::Walk
            && edge->blocker < 0 && edge->rise <= bot.step && (bot.turningTo == edge->id || bot.stuck >= 3)
            && !clearWalk(bot, bot.pos, waypoint, true);
        // Running into the corner next to a ledge doesn't help to get up there.
        // Nor does jumping up and down in front of an open door leaf.
        bool ledge = bot.unsupported && (bot.footing || (bot.stuck >= 3 && !bot.jetpack && !bot.underwater)) && room.concave && edge && edge->passage == Passage::Walk
            && edge->blocker < 0 && edge->rise > bot.step && range <= 1100.;
        if (ledge)
        {
            auto const line = std::find_if(bot.outline.begin(), bot.outline.end(), [edge](Boundary const& w) { return w.wallNum == edge->id; });
            double const width = line == bot.outline.end() ? 0. : distance(line->a, line->b);
            ledge = width >= 1.;
            if (ledge)
            {
                vec3_t const front{ int(waypoint.x - (double(line->b.y) - line->a.y) * 240. / width), int(waypoint.y + (double(line->b.x) - line->a.x) * 240. / width), waypoint.z };
                ledge = !clearWalk(bot, bot.pos, front, true);
            }
        }
        bool const cubicles = !edge && std::any_of(world.innerDoors.begin(), world.innerDoors.end(), [&](InnerDoor const& door) { return door.room == bot.sector; });
        // Neither a target nor a switch can be reached through a wall.
        bool const cornered = bot.unsupported && bot.footing && !edge && hasGoal && !clearWalk(bot, bot.pos, waypoint, true);
        bool const followRoomBends = blockedApproach || turning || ledge || cornered || localBossSupply || cubicles || (range > 1100. && (objective || catchingUp
            || (bot.unsupported && !bot.bossFight && (hasGoal || edge) && (!edge || (edge->passage == Passage::Walk && !watched)) && room.concave)));
        bool const wading = (objective || catchingUp) && bot.surfaceWater && room.damaging && range > 1400. && !bot.jetpack && !bot.inventory[GET_BOOTS];
        if (wading) plan.jump = bot.grounded;
        // The straight way out can be blocked by what stands in the middle.
        if (wading && (!bot.unsupported || !room.concave || clearWalk(bot, bot.pos, waypoint, true))) {}
        // A rescue or supply run across a concave room must follow the same
        // bends, or it can repeatedly lead back through the previous exit.
        else if (!airborne && followRoomBends && (!edge || edge->rise >= -LongDrop) && nextBend(bot, edge, waypoint, plan.approach, plan.turn, ledge))
        {
            plan.turn.until = world.tick + TickRate;
            plan.followBend = plan.precise = !wading;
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
            plan.takeFall = bot.desperate && !world.rooms[edge->destination].severeHazard
                && (bot.resigned || fallDamage(-edge->rise) < bot.health);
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
                // Whoever bumps into someone in midair falls short. Get rid of them first.
                bool const obstructed = bot.unsupported && world.duke && range < 600. && bot.grounded && std::any_of(bot.threats.begin(), bot.threats.end(), [&](Threat const& enemy) {
                    return enemy.health > 0 && !enemy.shrunk && enemy.pos.z < bot.pos.z + world.height && enemy.pos.z > bot.pos.z - (72 << 8)
                        && segmentDistance(bot.pos, edge->arrival, enemy.pos.x, enemy.pos.y) < 480.; });
                if (obstructed)
                {
                    coopCombat(world, bot, plan);
                    plan.waitingForTransport = plan.targetId >= 0;
                }
                // A moving lip may never come to rest at the launch point.
                if (range < (edge->moving ? 420. : 48.) && bot.grounded && !obstructed)
                {
                    plan.jump = true;
                    plan.jumpTo = edge->destination;
                    plan.approach = edge->arrival;
                    plan.move = plan.look = direction(bot.pos, edge->arrival);
                }
                else
                {
                    plan.precise = plan.leapAhead = true;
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
                    plan.weapon = grateWeapon(world, bot);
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
                plan.jump = edge->blocker < 0 && (edge->rise > bot.step || (climbing && bot.grounded));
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
                    plan.weapon = grateWeapon(world, bot);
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
            if (edge->passage == Passage::Transport && bot.warped)
            {
                // It doesn't take the bot back before stepping off.
                double nearest = Unreachable;
                for (auto const& way : room.portals)
                    if (way.passage == Passage::Walk && way.rise <= bot.step && !avoiding(bot, way.id) && distance(bot.pos, way.pos) < nearest)
                    {
                        nearest = distance(bot.pos, way.pos);
                        plan.precise = true;
                        plan.approach = way.arrival;
                        plan.speed = 80;
                        desired = direction(bot.pos, way.arrival);
                    }
            }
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
    // Nothing is wrong with a curb which has to wait for the bot to grow.
    if (world.duke && bot.unsupported && bot.shrunk && plan.portal >= 0)
        for (auto const& exit : world.rooms[bot.sector].portals)
            if (exit.id == plan.portal && exit.rise > 0 && exit.passage != Passage::Door && distance(bot.pos, exit.pos) < 1100.) plan.waitingForTransport = true;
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
            // Neither get caught on the lintel.
            if (bot.unsupported && e && e->passage == Passage::Walk) depth = std::max(depth, e->ceiling + (18 << 8));
            plan.crouch = !surface && bot.pos.z < depth - (12 << 8);
            plan.jump = surface || bot.pos.z > depth + (12 << 8);
            if (world.duke && bot.unsupported && e && e->passage == Passage::Walk && e->rise > bot.step)
            {
                // Between the lintel and a high sill there may be little room to spare.
                int64_t const top = int64_t(e->ceiling) + (4 << 8), bottom = int64_t(e->arrival.z) + world.height - bot.step;
                if (top < bottom && bottom - top < (32 << 8)) plan.swimDepth = int((top + bottom) / 2);
            }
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
            plan.leadOffset = leadOffset(bot.pos, combatTarget->pos, combatTarget->drift, speed);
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
        if (bot.duel.sniping)
        {
            // Nothing which explodes next to a corner.
            for (auto const& gun : { std::make_pair(int(SHRINKER_WEAPON__STATIC), 1), std::make_pair(int(CHAINGUN_WEAPON__STATIC), 30), std::make_pair(int(SHOTGUN_WEAPON__STATIC), 3),
                    std::make_pair(int(PISTOL_WEAPON__STATIC), 10), std::make_pair(int(CHAINGUN_WEAPON__STATIC), 1), std::make_pair(int(SHOTGUN_WEAPON__STATIC), 1),
                    std::make_pair(int(PISTOL_WEAPON__STATIC), 1) })
            {
                if (!armed(bot, world.weaponIds[gun.first]) || bot.ammo[world.weaponIds[gun.first]] < gun.second) continue;
                if (gun.first == SHRINKER_WEAPON__STATIC && int32_t(bot.duel.legsHidden - world.tick) > 0) continue;
                plan.weapon = world.weaponIds[gun.first];
                plan.raise = true;
                return;
            }
        }
        double const range = distance(bot.pos, enemy.pos);
        if (enemy.miniboss && range < 9000.)
        {
            if (!foe || range < distance(bot.pos, foe->pos)) foe = &enemy;
        }
        else if (enemy.visible && !bot.duel.active) return;
    }
    if (!foe && armed(bot, world.weaponIds[SHRINKER_WEAPON__STATIC])
        && std::any_of(world.ambushes.begin(), world.ambushes.end(), [&](vec3_t const& spot) { return distance(spot, bot.pos) < 5000.; }))
    {
        plan.weapon = world.weaponIds[SHRINKER_WEAPON__STATIC];
        plan.raise = true;
        return;
    }
    if (!foe)
    {
        // Neither should an enforcer find the bot with an empty or slow one.
        for (auto const& enemy : bot.threats)
            if ((enemy.enforcer || enemy.commander) && enemy.health > 0 && !enemy.shrunk && !enemy.shrinking && distance(bot.pos, enemy.pos) < 6000.
                && (!foe || distance(bot.pos, enemy.pos) < distance(bot.pos, foe->pos))) foe = &enemy;
        if (!foe)
        {
            if (bot.weapon != world.weaponIds[SHOTGUN_WEAPON__STATIC] || !sparingShells(world, bot, 40) || world.bossEncounter
                || std::any_of(bot.threats.begin(), bot.threats.end(), [&](Threat const& enemy) {
                    return (enemy.enforcer || enemy.commander) && enemy.health > 0 && !enemy.shrunk && distance(bot.pos, enemy.pos) < 8000.; })) return;
            plan.weapon = world.weaponIds[CHAINGUN_WEAPON__STATIC];
            plan.raise = true;
            return;
        }
        // An enforcer jumps out of the way of most rockets. A commander doesn't, but
        // changing weapons in front of him is worse than anything else.
        bool const dry = usableAmmo(bot, world.weaponIds[SHOTGUN_WEAPON__STATIC]) < 3;
        bool const crystal = foe->commander && soloWeapon(world, bot, *foe, clamp(distance(bot.pos, foe->pos), 1000., 4000.), false) == SHRINKER_WEAPON__STATIC;
        int kind = crystal ? SHRINKER_WEAPON__STATIC : !foe->commander && !dry ? goodGun(world, bot)
            : bot.ammo[world.weaponIds[DEVISTATOR_WEAPON__STATIC]] >= 20 && armed(bot, world.weaponIds[DEVISTATOR_WEAPON__STATIC])
                && !world.bossEncounter && !bot.launchBlocked ? DEVISTATOR_WEAPON__STATIC : -1;
        if (kind < 0) kind = soloWeapon(world, bot, *foe, clamp(distance(bot.pos, foe->pos), 3100., 4000.), false);
        if (kind < 0 || kind == KNEE_WEAPON__STATIC || bot.weapon == world.weaponIds[kind]) return;
        plan.weapon = world.weaponIds[kind];
        plan.raise = true;
        return;
    }
    // It can be a lot closer by the time they meet.
    int const kind = soloWeapon(world, bot, *foe, bot.duel.active ? distance(bot.duel.corner, foe->pos) : std::min(distance(bot.pos, foe->pos), 3500.), false);
    if (kind != SHRINKER_WEAPON__STATIC && kind != RPG_WEAPON__STATIC && kind != DEVISTATOR_WEAPON__STATIC) return;
    plan.weapon = world.weaponIds[kind];
    plan.raise = true;
    // Don't run into it before the weapon is ready.
    if (bot.weapon == plan.weapon || foe->visible || bot.duel.active || bot.underFire || !bot.grounded || bot.surfaceWater || bot.underwater
        || world.rooms[bot.sector].moving || world.rooms[bot.sector].damaging || distance(bot.pos, foe->pos) > 5000. || plan.jump || plan.jumpTo >= 0
        || bot.crossing >= 0 || plan.open || std::any_of(bot.threats.begin(), bot.threats.end(), [](Threat const& enemy) { return enemy.visible && enemy.health > 0 && !enemy.shrunk; })) return;
    plan.precise = plan.waitingForTransport = true;
    plan.approach = bot.pos;
    plan.sprint = false;
    plan.climb = 0;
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

// A commander hurts a lot by spinning around once it gets close. Running is
// faster than its flight, though, as long as it doesn't lead past it.
void shunSpin(Snapshot const& world, BotState const& bot, Plan& plan)
{
    if (!world.duke || !world.coop || !bot.unsupported || bot.shrunk || bot.shielded || !(bot.grounded || bot.jetpack) || bot.crossing >= 0
        || plan.jump || plan.jumpTo >= 0 || plan.takeFall || plan.climb || plan.open || plan.duct.sector >= 0 || world.rooms[bot.sector].severeHazard) return;
    Threat const* foe = nullptr;
    double nearest = 1900.;
    for (auto const& enemy : bot.threats)
    {
        if (!enemy.commander || enemy.health <= 0 || enemy.shrunk || enemy.shrinking) continue;
        double const range = std::hypot(distance(bot.pos, enemy.pos), (double(enemy.pos.z) - bot.pos.z) / 16.);
        if (range >= (enemy.visible ? nearest : std::min(nearest, 1300.))) continue;
        nearest = range;
        foe = &enemy;
    }
    if (!foe) return;
    int const away = direction(foe->pos, bot.pos);
    int const move = plan.precise ? direction(bot.pos, plan.approach) : plan.move;
    if (!plan.waitingForTransport && (!plan.precise || distance(bot.pos, plan.approach) > 600.) && std::abs(angleDifference(move, away)) < 300) return;
    int const flight = movement(world, bot, away, false, -1, false, true, true);
    if (distance(bot.probes[flight * Directions / 2048].pos, bot.pos) < 96.) return;
    plan.move = flight;
    plan.precise = plan.waitingForTransport = plan.followBend = plan.hiding = false;
    plan.portal = -1;
}

// Where to run when the ceiling is coming down? Leave each room on the way
// before it gets there.
int outrunCeiling(Snapshot const& world, BotState const& bot)
{
    if (!world.duke || !world.coop || bot.health <= 0 || bot.down || bot.out || unsigned(bot.sector) >= world.rooms.size()
        || world.rooms[bot.sector].closing == INT32_MAX) return -1;
    auto const paths = routes(world, bot, false);
    int best = -1;
    bool bestInTime = false;
    for (size_t i = 0; i < paths.size(); ++i)
    {
        if (!paths[i].first || paths[i].activation || world.rooms[i].closing != INT32_MAX || world.rooms[i].severeHazard) continue;
        bool inTime = true;
        for (int at = int(i), steps = 0; at != bot.sector && at >= 0 && steps < 64; at = paths[at].previous, ++steps)
        {
            int const from = paths[at].previous;
            if (from >= 0 && world.rooms[from].closing != INT32_MAX && paths[at].cost / 130. + 4. > world.rooms[from].closing) inTime = false;
        }
        if (best >= 0 && (bestInTime != inTime ? bestInTime : paths[best].cost <= paths[i].cost)) continue;
        best = int(i);
        bestInTime = inTime;
    }
    return best;
}

// Nobody has to win the last fight in front of the exit. Go and take it.
int findExit(Snapshot const& world, BotState const& bot)
{
    if (!world.duke || !world.coop || !bot.unsupported || bot.health <= 0 || bot.down || bot.out || bot.shrunk || world.bossEncounter || world.guardedExit
        || unsigned(bot.sector) >= world.rooms.size() || bot.crossing >= 0 || bot.dashTo >= 0 || bot.jumpTo >= 0) return -1;
    if (std::none_of(bot.threats.begin(), bot.threats.end(), [&](Threat const& enemy) {
            return enemy.health > 0 && !enemy.egg && (enemy.visible || ((enemy.miniboss || enemy.commander) && distance(bot.pos, enemy.pos) < 5000.)); })
        && !bot.holdout.active && !bot.duel.active) return -1;
    auto const paths = routes(world, bot, false);
    double nearest = bot.leaving ? 10000. : 7000.;
    int best = -1;
    for (size_t i = 0; i < world.objectives.size(); ++i)
    {
        auto const& obj = world.objectives[i];
        if ((obj.task != Task::Exit && obj.task != Task::Button) || obj.gate != GateUse::Ordinary || (obj.access & ~bot.accessMask)
            || std::find(bot.avoidObjectives.begin(), bot.avoidObjectives.end(), obj.sprite) != bot.avoidObjectives.end()) continue;
        auto const& route = paths[obj.sector];
        if (route.cost == Unreachable || route.activation || route.injury >= bot.health - 5) continue;
        double const trip = travel(paths, obj.sector, obj.pos);
        if (trip >= nearest) continue;
        // Don't run past a battlelord which a single crystal takes care of.
        // Nor wait next to one for the end of the level.
        if ((trip > 1000. || obj.slow) && armed(bot, world.weaponIds[SHRINKER_WEAPON__STATIC])
            && ((obj.slow && bot.arriving) || std::any_of(bot.threats.begin(), bot.threats.end(), [&](Threat const& enemy) {
                return enemy.miniboss && enemy.health > 0 && !enemy.shrunk && !enemy.shrinking && distance(enemy.pos, obj.pos) < 3500.; }))) continue;
        nearest = trip;
        best = int(i);
    }
    return best;
}

// Whoever stays in a fight half dead loses it, and everything collected so far
// with it. Break off and come back after picking up something to heal with, as
// long as the way there doesn't lead past the enemies.
int findCure(Snapshot const& world, BotState const& bot)
{
    if (!world.duke || !world.coop || !bot.unsupported || bot.health <= 0 || bot.down || bot.out || bot.shrunk || bot.shielded || bot.bossFight
        || unsigned(bot.sector) >= world.rooms.size() || world.rooms[bot.sector].severeHazard || bot.inventory[GET_FIRSTAID] > 0
        || bot.crossing >= 0 || bot.dashTo >= 0 || bot.jumpTo >= 0) return -1;
    if (bot.health + std::min(bot.inventory[GET_SHIELD], bot.health) / 4 >= (bot.retreating ? 75 : 45)) return -1;
    std::vector<Threat const*> foes;
    int menace = 0;
    for (auto const& enemy : bot.threats)
    {
        if (enemy.health <= 1 || enemy.egg || enemy.slime || enemy.shrunk || enemy.shrinking || enemy.protectedTarget) continue;
        foes.push_back(&enemy);
        if (enemy.visible || ((enemy.miniboss || enemy.commander || enemy.enforcer) && distance(bot.pos, enemy.pos) < 6000.))
            menace += enemy.health >= 75 || enemy.drone ? 2 : 1;
    }
    // A weak one is dealt with faster than avoided.
    if (!bot.retreating && menace < (bot.health < 25 ? 1 : 2)) return -1;
    auto const paths = routes(world, bot, false);
    for (auto const& obj : world.objectives)
        if ((obj.task == Task::Exit || obj.task == Task::Button) && travel(paths, obj.sector, obj.pos) < 4000.) return -1;
    double least = Unreachable;
    int best = -1;
    for (size_t i = 0; i < world.pickups.size(); ++i)
    {
        auto const& item = world.pickups[i];
        bool const armor = item.kind == PickupKind::Armor;
        if (!item.available || (!recoveryPickup(item) && (!armor || bot.inventory[GET_SHIELD] >= 50)) || avoidingPickup(bot, item.sprite)) continue;
        auto const& route = paths[item.sector];
        if (route.cost == Unreachable || route.activation || route.injury >= bot.health - 5) continue;
        double const trip = travel(paths, item.sector, item.pos);
        if (trip > (bot.retreating ? 45000. : 35000.)) continue;
        double risk = 0.;
        vec3_t const start = route.first ? route.first->pos : item.pos;
        for (auto const* enemy : foes)
        {
            double const range = distance(bot.pos, enemy->pos);
            bool past = distance(item.pos, enemy->pos) < 2500.;
            for (int at = item.sector, steps = 0; !past && at != bot.sector && at >= 0 && steps < 128; at = paths[at].previous, ++steps)
                past = std::abs(int64_t(paths[at].arrival.z) - enemy->pos.z) < 2 * LongDrop
                    && distance(paths[at].arrival, enemy->pos) < std::min(1500., range);
            if (past) risk += enemy->miniboss || enemy->commander ? 20000. : 10000.;
            else if (enemy->visible && range < distance(bot.pos, start) + 2000.
                && std::abs(angleDifference(direction(bot.pos, start), direction(bot.pos, enemy->pos))) < 300) risk += 8000.;
        }
        double const cost = (trip + risk) * (item.sprite == bot.fetching ? .7 : 1.) - item.value * 60. + (armor ? 5000. : 0.);
        if (risk > 24000. || cost >= least) continue;
        least = cost;
        best = int(i);
    }
    return best;
}

// Has the bot lost the way to the item which it was about to fetch?
int lostPickup(Snapshot const& world, BotState const& bot)
{
    if (!world.duke || !bot.unsupported || !bot.footing || bot.wanted < 0 || bot.shrunk) return -1;
    auto const item = std::find_if(world.pickups.begin(), world.pickups.end(), [&](Pickup const& pickup) { return pickup.sprite == bot.wanted; });
    if (item == world.pickups.end() || !item->available || item->sector == bot.sector) return -1;
    return routes(world, bot, false)[item->sector].cost == Unreachable ? item->sprite : -1;
}

// Does a shrunken player have to hurry to get through a low passage in time?
bool tunnelAhead(Snapshot const& world, BotState const& bot)
{
    if (!world.duke || !bot.unsupported || !bot.shrunk || unsigned(bot.sector) >= world.rooms.size()) return false;
    if (world.rooms[bot.sector].low) return true;
    BotState grown = bot;
    grown.shrunk = false;
    grown.shrunkFor = -1;
    auto const small = routes(world, bot, false), tall = routes(world, grown, false);
    return std::any_of(world.objectives.begin(), world.objectives.end(), [&](Objective const& next) {
        return next.task != Task::Shrinker && small[next.sector].cost != Unreachable && tall[next.sector].cost == Unreachable; });
}

Decisions decide(Snapshot const& world)
{
    Decisions result{};
    std::vector<bool> claimedPickups(world.pickups.size());
    for (int i = 0; i < MAXPLAYERS; ++i)
    {
        int const p = (i + world.tick / TickRate) % MAXPLAYERS;
        if (!(world.mask & BIT(p))) continue;
        int const runTo = outrunCeiling(world, world.players[p]);
        if (runTo >= 0)
        {
            // Nothing else matters now.
            Snapshot trap = world;
            auto& bot = trap.players[p];
            bot.runTo = runTo;
            bot.threats.clear();
            bot.underFire = false;
            trap.objectives.clear();
            for (auto& pickup : trap.pickups) pickup.available = false;
            result[p] = decideBot(trap, p, claimedPickups);
            continue;
        }
        auto const ignoreEnemies = [p](Snapshot& calm) {
            auto& bot = calm.players[p];
            bot.threats.clear();
            bot.underFire = bot.seekCover = false;
            bot.duel = {};
            bot.holdout = {};
            bot.peek = {};
            bot.ambush = {};
        };
        auto const shootOnTheRun = [&world, p](Plan& plan) {
            if (!plan.jump && plan.doorSector < 0 && plan.panel < 0 && plan.duct.sector < 0 && !plan.open) coopCombat(world, world.players[p], plan);
            climbToExit(world, p, plan);
        };
        int const exit = findExit(world, world.players[p]);
        if (exit >= 0)
        {
            Snapshot calm = world;
            ignoreEnemies(calm);
            calm.objectives.assign(1, world.objectives[exit]);
            for (auto& pickup : calm.pickups) pickup.available = false;
            calm.springs.clear();
            result[p] = decideBot(calm, p, claimedPickups);
            if (result[p].objective == world.objectives[exit].sprite)
            {
                shootOnTheRun(result[p]);
                result[p].leaving = true;
                continue;
            }
        }
        int const cure = findCure(world, world.players[p]);
        if (cure >= 0)
        {
            Snapshot calm = world;
            ignoreEnemies(calm);
            auto& bot = calm.players[p];
            calm.objectives.clear();
            for (size_t j = 0; j < calm.pickups.size(); ++j) calm.pickups[j].available &= int(j) == cure;
            bot.cure = calm.pickups[cure].sprite;
            result[p] = decideBot(calm, p, claimedPickups);
            if (result[p].pickup == cure)
            {
                shootOnTheRun(result[p]);
                result[p].retreating = true;
                claimedPickups[cure] = true;
                continue;
            }
        }
        result[p] = decideBot(world, p, claimedPickups);
        climbToExit(world, p, result[p]);
        result[p].staySmall = tunnelAhead(world, world.players[p]);
        result[p].lostPickup = lostPickup(world, world.players[p]);
        raiseShrinker(world, world.players[p], result[p]);
        shunSpin(world, world.players[p], result[p]);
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

// Some items lie inside of a machine. Nobody gets there before it is destroyed.
bool enclosed(spritetype const& item)
{
    if (!DUKE || !rules::coop()) return false;
    for (int i = headspritesect[item.sectnum]; i >= 0; i = nextspritesect[i])
    {
        auto const& shell = sprite[i];
        // It is enough to come close to an item, so nothing smaller than a reactor keeps anyone away.
        if (&shell == &item || (tilesiz[shell.picnum].x * shell.xrepeat) >> 2 < 1200) continue;
        if (!(shell.cstat & 1) || (shell.cstat & 48) || !shell.xrepeat || A_CheckEnemySprite(&shell)
            || distance({ item.x, item.y, 0 }, { shell.x, shell.y, 0 }) > 160.) continue;
        int const top = shell.z - ((tilesiz[shell.picnum].y * shell.yrepeat) << 2);
        if (item.z <= shell.z + ZOFFSET6 && item.z > top) return true;
    }
    return false;
}

void findSector(int x, int y, int16_t& sec);
bool hasStandingRoom(vec3_t const& pos, int sectorNum);

void addSprings(Snapshot& world)
{
    // The game measures the distance to the water along the axes.
    constexpr int Reach = 620;
    if (!world.duke || !world.coop) return;
    for (int status : { STAT_DEFAULT, STAT_ACTOR, STAT_ZOMBIEACTOR, STAT_STANDABLE, STAT_MISC })
        for (int i = headspritestat[status]; i >= 0; i = nextspritestat[i])
        {
            auto const& s = sprite[i];
            bool const running = s.picnum == TOILETWATER;
            if (!running && s.picnum != TOILET && s.picnum != STALL && s.picnum != HYDRENT
                && (s.picnum < WATERFOUNTAIN || s.picnum > WATERFOUNTAIN + 2)) continue;
            if (!validSector(s.sectnum) || (s.cstat & 32768) || !s.xrepeat) continue;
            // Bullets fly right through some of them.
            if (!running && !(s.cstat & 256)) continue;
            bool found = false;
            for (int reach : { 560, 440, 340 })
            {
                for (int turn : { 0, 256, -256, 512, -512, 768, -768, 1024 })
                {
                    int const angle = (s.ang + turn) & 2047;
                    int const dx = mulscale14(reach, sintable[(angle + 512) & 2047]), dy = mulscale14(reach, sintable[angle]);
                    if (std::abs(dx) + std::abs(dy) > Reach) continue;
                    vec3_t pos{ s.x + dx, s.y + dy, s.z };
                    int16_t sec = s.sectnum;
                    findSector(pos.x, pos.y, sec);
                    if (!validSector(sec) || world.rooms[sec].damaging || world.rooms[sec].severeHazard || world.rooms[sec].water) continue;
                    int const floor = getflorzofslope(sec, pos.x, pos.y);
                    pos.z = floor - world.height;
                    if (std::abs(int64_t(floor) - s.z) > (32 << 8) || !visible(pos, sec, { s.x, s.y, s.z - (16 << 8) }, s.sectnum)
                        || !hasStandingRoom(pos, sec)) continue;
                    world.springs.push_back({ pos, s.xyz, sec, i, running });
                    found = true;
                    break;
                }
                if (found) break;
            }
        }
}

bool aliveEnemy(int i);
bool smallLord(int i);
bool spentLord(spritetype const& s);
bool untouchable(int i);

// How dangerous is it to fetch what lies there?
int countGuards(vec3_t const& pos)
{
    int guards = 0;
    for (int status : { STAT_ACTOR, STAT_ZOMBIEACTOR })
        for (int i = headspritestat[status]; i >= 0; i = nextspritestat[i])
        {
            auto const& s = sprite[i];
            if (distance(s.xyz, pos) > 3500. || std::abs(int64_t(s.z) - pos.z) > (128 << 8) || !A_CheckEnemySprite(&s) || !aliveEnemy(i)) continue;
            guards += s.picnum == EGG ? 0 : smallLord(i) ? 6 : s.picnum == LIZMAN || s.picnum == COMMANDER ? 3 : 1;
        }
    return guards;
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
                bool const available = s.xrepeat > 0 && !(s.cstat & 32768) && !deadlyPit(s) && !enclosed(s);
                if (available || item.kind == PickupKind::Armor)
                    world.pickups.push_back({ { s.x, s.y, s.z - world.height }, s.sectnum, index, s.picnum, i,
                                              item.kind, available, item.kind == PickupKind::Weapon && GTFLAGS(GAMETYPE_WEAPSTAY) && s.owner == i, item.value,
                                              world.duke && world.coop && available && item.value >= 50.f && item.kind == PickupKind::Health ? countGuards(s.xyz) : 0 });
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

bool hasTransporter(int sectorNum)
{
    if (sector[sectorNum].lotag) return false;
    for (int i = headspritesect[sectorNum]; i >= 0; i = nextspritesect[i])
        if (sprite[i].statnum == STAT_TRANSPORT && sprite[i].owner != i && actor[i].t_data[4]) return true;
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
    // An island has no jambs. Any edge of it will do, but it takes a purpose to
    // step onto one, or something to leave: that of a transporter.
    if (last == a.nextwall) return DUKE && (hasTransporter(from) || hasTransporter(inner));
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

// Zero for the switches anybody can use.
int switchTile(int tile)
{
    for (int const pic : { DIPSWITCH2, DIPSWITCH3, SLOTDOOR, SPACEDOORSWITCH,
                           HANDSWITCH, PULLSWITCH, LIGHTSWITCH, LIGHTSWITCH2, SPACELIGHTSWITCH })
        if (tile == pic || tile == pic + 1) return 0;
    return -1;
}

int switchAccessMask(spritetype const& s)
{
    if (s.picnum == ACCESSSWITCH || s.picnum == ACCESSSWITCH2)
        return accessMaskForPalette(s.pal);
    return switchTile(s.picnum);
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
// Rooms of a map may overlap. Look for the one which holds a spot among those
// connected to the room beside it before asking for just any.
void findSector(int x, int y, int16_t& sec)
{
    int16_t near = sec;
    if (DUKE && rules::coop() && validSector(sec)) updatesectorneighbor(x, y, &near, 2048, 2048);
    else near = -1;
    if (validSector(near)) sec = near;
    else updatesector(x, y, &sec);
}

// A coloured button takes a detour to a secret level. Only use one where there
// is no ordinary way out. Buttons parked outside of the map are out of reach.
bool exitButton(spritetype const& s)
{
    auto const button = [](spritetype const& b) {
        return b.picnum == NUKEBUTTON && validSector(b.sectnum) && klabs(b.x) < BXY_MAX && klabs(b.y) < BXY_MAX;
    };
    if (!button(s)) return false;
    if (!s.pal) return true;
    if (!DUKE) return false;
    for (int n = 0; n < numsectors; ++n)
        if (sector[n].lotag == -1 || sector[n].lotag == -2) return false;
    for (int status : { STAT_DEFAULT, STAT_MISC, STAT_ACTOR, STAT_ZOMBIEACTOR, STAT_FX })
        for (int i = headspritestat[status]; i >= 0; i = nextspritestat[i])
            if (!sprite[i].pal && (button(sprite[i]) || (bossTile(sprite[i].picnum) && sprite[i].extra > 0 && sprite[i].xrepeat)
                || (sprite[i].picnum == RESPAWN && bossTile(sprite[i].hitag)))) return false;
    return true;
}

std::vector<int> exitDistances(Snapshot const& world)
{
    std::vector<std::vector<int>> previous(numsectors);
    std::vector<int> hops(numsectors, INT32_MAX), queue;
    for (int status : { STAT_DEFAULT, STAT_MISC })
        for (int i = headspritestat[status]; i >= 0; i = nextspritestat[i])
            if (exitButton(sprite[i]))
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

// The game's own list of enemies lacks some of those who still sleep at their
// post. They only count as one after they have woken up.
bool enemySprite(spritetype const& s)
{
    return A_CheckEnemySprite(&s)
        || (DUKE && (s.picnum == BOSS1STAYPUT || s.picnum == LIZMANSTAYPUT || s.picnum == OCTABRAINSTAYPUT));
}

// Until then, nothing hurts them or wakes them up, except for the sight of a
// player.
bool untouchable(int i) { return DUKE && sprite[i].statnum == STAT_ZOMBIEACTOR && !A_CheckEnemySprite(&sprite[i]); }

// Battlelords and commanders shoot for a few seconds in a row, whether they see
// anyone or not, and then have to pause. Their pose gives it away.
bool raisedGun(int i)
{
    int const action = AC_ACTION_ID(actor[i].t_data);
    if (!DUKE || action <= 0 || sprite[i].extra <= 0) return false;
    int const frame = apScript[action + ACTION_STARTFRAME];
    // Flinching, a battlelord returns fire right away.
    if (sprite[i].picnum == BOSS1) return BOSS1 + frame == BOSS1SHOOT || frame == 50;
    return sprite[i].picnum == COMMANDER && frame == 20;
}

// The ray has no effect on anyone smaller than this, such as someone who was hit
// by something else while shrinking, and stopped at that.
constexpr int SmallestShrinkable = 24;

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

// The largest size of each enemy so far, and what it does while it shrinks.
struct EnemySize
{
    int16_t picnum = -1;
    uint8_t largest = 0, last = 0;
    int ai = -1, shrunkAi = -1;
};
std::array<EnemySize, MAXSPRITES> enemySizes{};

// Someone who gets hurt while being small can come to his senses again. He stays
// small, but nobody can step on him any longer, and he hits as hard as ever.
bool recoveredEnemy(int i)
{
    auto const& s = sprite[i];
    auto& size = enemySizes[i];
    int const ai = AC_AI_ID(actor[i].t_data);
    if (size.picnum != s.picnum) size = { s.picnum, s.xrepeat, s.xrepeat, ai, -1 };
    if (s.xrepeat > size.largest) size.largest = s.xrepeat;
    if (s.xrepeat < size.last && (size.shrunkAi < 0 || ai == size.ai)) size.shrunkAi = ai;
    if (s.xrepeat + 2 >= size.largest) size.shrunkAi = -1;
    size.last = s.xrepeat;
    size.ai = ai;
    return rules::coop() && size.shrunkAi >= 0 && ai != size.shrunkAi;
}

bool shrunkEnemy(spritetype const& s)
{
    return shrinkableEnemy(s) && s.xrepeat < 24 && s.yrepeat < 24 && !recoveredEnemy(int(&s - &sprite[0]));
}

// After a hit it takes a while to get small.
bool shrinkingEnemy(int i)
{
    auto const& s = sprite[i];
    return shrinkableEnemy(s) && !recoveredEnemy(i) && s.xrepeat + 2 < enemySizes[i].largest;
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
    int z = s.z - 2 * (s.yrepeat * tilesiz[s.picnum].y);
    if (DUKE && rules::coop() && validSector(s.sectnum) && A_CheckEnemySprite(&s))
    {
        // An explosion can lift the ground around someone. Only what is still
        // above it can be hit.
        int const floor = getflorzofslope(s.sectnum, s.x, s.y), top = 2 * z - s.z;
        if (z > floor - (4 << 8) && top < floor - (8 << 8)) z = top + (floor - top) / 2;
    }
    return { s.x, s.y, z };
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

bool clipToPoint(vec3_t from, int16_t fromSector, vec3_t const& to, int toSector, int step);
uint32_t openingShape(int portal);

void observeDepths(Snapshot const& world, BotState& bot, DukePlayer_t const& p, int slot);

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
            // The corner of a wall is no cover. A step to the side is enough to get hurt.
            for (int dx : { 0, -224, 224 })
                for (int dy : { 0, -224, 224 })
                {
                    vec3_t const at{ pos.x + dx, pos.y + dy, pos.z };
                    int16_t there = int16_t(sectorNum);
                    if (dx || dy)
                    {
                        updatesector(at.x, at.y, &there);
                        if (!validSector(there) || !clipToPoint(pos, int16_t(sectorNum), at, there, 20 << 8)) continue;
                    }
                    if (visible(at, there, { bomb.x, bomb.y, bomb.z - (12 << 8) }, bomb.sectnum)
                        || visible({ at.x, at.y, at.z + (24 << 8) }, there, { bomb.x, bomb.y, bomb.z - (4 << 8) }, bomb.sectnum)) return true;
                }
        }
    return false;
}

// The most damage the player's own pipebombs can do to them right now.
int ownBlastDamage(DukePlayer_t const& p)
{
    int damage = 0;
    for (int status : { STAT_ACTOR, STAT_ZOMBIEACTOR })
        for (int i = headspritestat[status]; i >= 0; i = nextspritestat[i])
        {
            auto const& bomb = sprite[i];
            if (bomb.picnum != HEAVYHBOMB || bomb.owner != p.i || !bomb.xrepeat) continue;
            double const range = distance(p.pos, bomb.xyz) / std::max(1, g_pipebombRadius);
            if (range < 1.1) damage += range < 1. / 3 ? bomb.extra : range < 2. / 3 ? bomb.extra * 3 / 4 : bomb.extra / 2;
        }
    return damage;
}

bool walkTo(DukePlayer_t const& p, vec3_t const& from, int fromSector, vec3_t& spot, int16_t& sectorNum, bool wade = false);

void findShelter(Snapshot const& world, BotState& bot, DukePlayer_t const& p, int slot)
{
    auto& state = slotStates[slot];
    if (!inOwnBlast(p, bot.pos, bot.sector)) return;
    // Running past the bomb means picking it up again.
    std::vector<vec3_t> bombs;
    for (int status : { STAT_ACTOR, STAT_ZOMBIEACTOR })
        for (int i = headspritestat[status]; i >= 0; i = nextspritestat[i])
            if (sprite[i].picnum == HEAVYHBOMB && sprite[i].owner == p.i && sprite[i].xrepeat) bombs.push_back(sprite[i].xyz);
    // But that is better than staying between several of them forever.
    bool const trapped = currentTick - state.noBombAt > 5 * TickRate;
    auto const past = [&](vec3_t const& to) {
        return state.alone && !trapped && std::any_of(bombs.begin(), bombs.end(), [&](vec3_t const& bomb) {
            return segmentDistance(bot.pos, to, bomb.x, bomb.y) < std::min(700., distance(bot.pos, bomb) - 60.); });
    };
    if (state.alone)
    {
        // Don't change the direction halfway, nor choose one in mid-air.
        if (state.shelterThrow == state.thrownAt && validSector(state.shelterSector) && !inOwnBlast(p, state.shelter, state.shelterSector))
        {
            bot.shelter = state.shelter;
            bot.shelterSector = state.shelterSector;
            return;
        }
        if (!p.on_ground && !p.jetpack_on && !bot.surfaceWater && !bot.underwater) return;
    }
    // A large room can be safe further away, or around a corner.
    if (p.on_ground)
        for (int range = 500; range <= 4000 && bot.shelterSector < 0; range += 500)
            for (int angle = 0; angle < 2048 && bot.shelterSector < 0; angle += 128)
            {
                vec3_t to = bot.pos;
                to.x += mulscale14(range, sintable[(angle + 512) & 2047]);
                to.y += mulscale14(range, sintable[angle]);
                int16_t there = -1;
                if (!walkTo(p, bot.pos, bot.sector, to, there, bot.surfaceWater) || world.rooms[there].damaging || world.rooms[there].moving
                    || past(to) || inOwnBlast(p, to, there)) continue;
                bot.shelter = to;
                bot.shelterSector = there;
            }
    auto const keep = [&] {
        state.shelter = bot.shelter;
        state.shelterSector = bot.shelterSector;
        state.shelterThrow = state.thrownAt;
    };
    if (bot.shelterSector >= 0) return keep();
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
    if (bot.shelterSector >= 0) keep();
}

// A visible spot can still be too close to a wall for the player's body.
bool hasStandingRoom(vec3_t const& pos, int sectorNum)
{
    vec3_t moved = pos;
    int16_t sec = sectorNum;
    return pushmove(&moved, &sec, 164, 4 << 8, 4 << 8, CLIPMASK0) >= 0 && distance(pos, moved) < 32.;
}

// The above only knows about walls. Nobody can stand inside of a statue either.
bool occupiedByProp(vec3_t const& pos)
{
    for (int status : { STAT_DEFAULT, STAT_ACTOR, STAT_ZOMBIEACTOR, STAT_STANDABLE, STAT_MISC })
        for (int i = headspritestat[status]; i >= 0; i = nextspritestat[i])
        {
            auto const& s = sprite[i];
            int const reach = 4 * s.clipdist + 164;
            if ((s.cstat & 49) != 1 || std::abs(int64_t(s.x) - pos.x) >= reach || std::abs(int64_t(s.y) - pos.y) >= reach
                || s.picnum == APLAYER || s.picnum == TRIPBOMB || s.xvel || enemySprite(s)) continue;
            int32_t height = 0;
            int const bottom = s.z + spriteheightofs(i, &height, 1);
            if (pos.z > bottom - height && pos.z < bottom + (4 << 8)) return true;
        }
    return false;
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

// A light switch can work a door as well.
bool shutDoor(int tag)
{
    for (int i = headspritestat[STAT_ACTIVATOR]; i >= 0; i = nextspritestat[i])
    {
        auto const& s = sprite[i];
        if (s.picnum != ACTIVATOR || s.lotag != tag || !validSector(s.sectnum)) continue;
        auto const& door = sector[s.sectnum];
        if ((door.lotag & 0xff) == ST_20_CEILING_DOOR && door.floorz == door.ceilingz) return true;
    }
    return false;
}

// A large floor which turns all the time is part of a ring, or there is one around it.
void addRings(Snapshot& world)
{
    for (size_t n = 0; n < world.rooms.size(); ++n)
    {
        auto& room = world.rooms[n];
        if (room.turn == 0.) continue;
        auto const& sec = sector[n];
        auto const radius = [&](int w) { return std::hypot(double(wall[w].x) - room.pivot.x, double(wall[w].y) - room.pivot.y); };
        double least = Unreachable, most = 0.;
        for (int w = sec.wallptr; w < sec.wallptr + sec.wallnum; ++w) least = std::min(least, radius(w)), most = std::max(most, radius(w));
        bool round = most * std::abs(room.turn) > 60.;
        double inner = 0.;
        for (int w = sec.wallptr; round && w < sec.wallptr + sec.wallnum; ++w)
        {
            double const r = radius(w);
            if (r > most * .9) continue;
            round = r < least * 1.1 + 100.;
            inner = std::max(inner, r);
        }
        if (!round) { room.turn = 0.; continue; }
        room.hub = inner;
        for (int w = sec.wallptr; w < sec.wallptr + sec.wallnum; ++w)
        {
            if (!validSector(wall[w].nextsector) || radius(w) <= most * .9) continue;
            auto& around = world.rooms[wall[w].nextsector];
            if (around.turn != 0.) continue;
            around.hub = most;
            around.pivot = room.pivot;
        }
    }
}

// A player who grows back in a low passage gets crushed, and an enemy who stands
// in front of an exit blocks it. Find out how far it is to an open one.
void markWaysOut(Snapshot& world)
{
    bool any = false;
    for (size_t n = 0; n < world.rooms.size(); ++n)
        any |= world.rooms[n].low = sector[n].floorz - sector[n].ceilingz < PHEIGHT && std::any_of(world.rooms[n].portals.begin(), world.rooms[n].portals.end(),
            [](Portal const& portal) { return portal.passage == Passage::Shrunk; });
    if (!any) return;
    // Someone who stays there for good is no reason to never go in. Take the risk
    // when nothing else has come of being small. But nobody gets past someone who
    // stands right in the opening, and a kick from in there only hits the sill.
    int wasted = 0;
    for (auto const& state : slotStates)
        if (state.alone) wasted = std::max(wasted, state.shrinking.wasted);
    bool const daring = wasted >= 2;
    auto const guarded = [&](Portal const& portal) {
        double const length = std::max(1., std::hypot(double(portal.span.x), double(portal.span.y)));
        double dx = -portal.span.y / length, dy = portal.span.x / length;
        if ((double(portal.arrival.x) - portal.seam.x) * dx + (double(portal.arrival.y) - portal.seam.y) * dy < 0.) dx = -dx, dy = -dy;
        for (int status : { STAT_ACTOR, STAT_ZOMBIEACTOR })
            for (int i = headspritestat[status]; i >= 0; i = nextspritestat[i])
            {
                auto const& s = sprite[i];
                // Those who beg for their life have no strength left, but are still in the way.
                if (!(s.cstat & 1) || !enemySprite(s) || std::abs(int64_t(s.z) - sector[portal.destination].floorz) > (60 << 8)) continue;
                // One who sleeps there won't move until it sees someone. Go in and wake it up.
                if (wasted >= 3 && status == STAT_ZOMBIEACTOR) continue;
                // The ones who are awake come closer.
                double const reach = 4. * s.clipdist + 164. + (daring ? -16. : status == STAT_ACTOR ? 300. : 30.);
                for (double ahead : { 0., 250., 500. })
                    if (ahead < (daring ? 300. : 600.) && std::max(std::abs(portal.seam.x + dx * ahead - s.x), std::abs(portal.seam.y + dy * ahead - s.y)) < reach) return true;
            }
        return false;
    };
    std::vector<Portal*> inside;
    for (auto& room : world.rooms)
        for (auto& portal : room.portals)
        {
            if (world.rooms[portal.destination].low) portal.wayOut = portal.anyOut = Unreachable, inside.push_back(&portal);
            else if (room.low && guarded(portal)) portal.wayOut = Unreachable;
        }
    for (bool changed = true; changed;)
    {
        changed = false;
        for (Portal* portal : inside)
            for (auto const& next : world.rooms[portal->destination].portals)
            {
                // Nobody that small can step up.
                if (next.rise > 0) continue;
                double const leg = distance(portal->arrival, next.pos);
                if (leg + next.wayOut < portal->wayOut - 1.) portal->wayOut = leg + next.wayOut, changed = true;
                if (leg + next.anyOut < portal->anyOut - 1.) portal->anyOut = leg + next.anyOut, changed = true;
            }
    }
}

// Those who survive the fall into a deep pit can still be lost. Look for places
// with nothing to do and no way out.
void markDeadEnds(Snapshot& world)
{
    constexpr size_t Largest = 16; // Rooms
    std::vector<bool> busy(world.rooms.size(), false);
    for (auto const& objective : world.objectives)
        if (validSector(objective.sector)) busy[objective.sector] = true;
    for (int n = 0; n < numsectors; ++n)
    {
        auto const& room = world.rooms[n];
        if (sector[n].lotag || room.moving || room.lift || room.rotating || room.turning || room.water || room.warpShaft
            || room.train >= 0 || room.swept) busy[n] = true;
    }
    for (auto const& control : world.controls)
        if (validSector(control.sector)) busy[control.sector] = true;
    for (int n = 0; n < numsectors; ++n)
    {
        std::vector<int> found { n };
        bool out = busy[n];
        for (size_t i = 0; i < found.size() && !out; ++i)
            for (auto const& portal : world.rooms[found[i]].portals)
            {
                if (portal.passage == Passage::Walk && portal.rise > JumpRise && !portal.moving && portal.blocker < 0) continue;
                // A leap or a bridge can start from a ledge far above the ground.
                if ((portal.passage == Passage::Leap || portal.passage == Passage::Bridge)
                    && int64_t(getflorzofslope(found[i], portal.pos.x, portal.pos.y)) - portal.pos.z > PHEIGHT + JumpRise) continue;
                if (std::find(found.begin(), found.end(), portal.destination) != found.end()) continue;
                found.push_back(portal.destination);
                if (busy[portal.destination] || found.size() > Largest) { out = true; break; }
            }
        world.rooms[n].deadEnd = deadEnds[n] = !out;
    }
}

// The controls which open the way to the boss, as long as it is shut.
std::vector<int> bossGates(Snapshot const& world)
{
    std::vector<int> queue, tags;
    std::vector<bool> near(world.rooms.size());
    for (int status : { STAT_ACTOR, STAT_ZOMBIEACTOR })
        for (int i = headspritestat[status]; i >= 0; i = nextspritestat[i])
            if (bossTile(sprite[i].picnum) && !sprite[i].pal && sprite[i].extra > 0 && sprite[i].xrepeat && validSector(sprite[i].sectnum)
                && !near[sprite[i].sectnum])
            {
                near[sprite[i].sectnum] = true;
                queue.push_back(sprite[i].sectnum);
            }
    if (queue.empty()) return tags;
    std::vector<std::vector<int>> previous(world.rooms.size());
    for (size_t n = 0; n < world.rooms.size(); ++n)
        for (auto const& edge : world.rooms[n].portals)
            if (!edge.controlTag && !edge.escapeOnly && (edge.rise <= HighestJump || edge.passage != Passage::Walk)) previous[edge.destination].push_back(int(n));
    for (size_t j = 0; j < queue.size(); ++j)
        for (int n : previous[queue[j]])
            if (!near[n]) near[n] = true, queue.push_back(n);
    for (size_t n = 0; n < world.rooms.size(); ++n)
        for (auto const& edge : world.rooms[n].portals)
            if (!near[n] && near[edge.destination] && edge.controlTag > 0 && std::find(tags.begin(), tags.end(), edge.controlTag) == tags.end())
                tags.push_back(edge.controlTag);
    return tags;
}

// The doors at both ends of an airlock share their switches: as one opens, the
// other one shuts.
bool airlock(Snapshot const& world, int tag, std::vector<bool>* opening = nullptr, std::vector<bool>* shutting = nullptr)
{
    bool opens = false, shuts = false;
    for (int n = 0; n < numsectors; ++n)
    {
        auto const& room = world.rooms[n];
        int const type = sector[n].lotag & 0xff;
        if (room.activatorTag != tag || room.moving || (type != ST_20_CEILING_DOOR && type != ST_22_SPLITTING_DOOR)) continue;
        bool const open = int64_t(sector[n].floorz) - sector[n].ceilingz >= world.height;
        (open ? shuts : opens) = true;
        if (auto* const list = open ? shutting : opening) (*list)[n] = true;
    }
    return opens && shuts;
}

// Is the door which a switch opens out of reach by the time the other one is shut?
bool shutsOut(Snapshot const& world, int from, int tag)
{
    std::vector<bool> opening(world.rooms.size()), seen(world.rooms.size());
    if (!validSector(from) || !airlock(world, tag, &opening, &seen)) return false;
    if (seen[from]) return true;
    std::vector<int> queue{ from };
    seen[from] = true;
    for (size_t i = 0; i < queue.size(); ++i)
    {
        if (opening[queue[i]]) return false;
        for (auto const& edge : world.rooms[queue[i]].portals)
            if (!seen[edge.destination] && (!edge.controlTag || edge.controlTag == tag) && (edge.rise <= HighestJump || edge.passage != Passage::Walk))
            {
                seen[edge.destination] = true;
                queue.push_back(edge.destination);
            }
    }
    return true;
}

// Use positions on the playable side of a control. The switch itself can
// sit on a wall or in a recess too shallow to hold a player.
void addObjectives(Snapshot& world)
{
    if (DUKE && world.coop)
        world.controls.erase(std::remove_if(world.controls.begin(), world.controls.end(), [&](DoorControl const& control) {
            return shutsOut(world, control.sector, control.tag); }), world.controls.end());
    auto const hops = exitDistances(world);
    auto const bossTags = DUKE && world.coop ? bossGates(world) : std::vector<int>{};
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

    int lastCrack = 0;
    for (int i = headspritestat[STAT_STANDABLE]; i >= 0; i = nextspritestat[i])
    {
        auto const& plate = sprite[i];
        if (plate.picnum >= CRACK1 && plate.picnum <= CRACK4 && plate.hitag > 0 && validSector(plate.sectnum))
        {
            if (world.coop && plate.hitag != lastCrack && world.cracks < 2)
            {
                lastCrack = plate.hitag;
                ++world.cracks;
            }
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
                    findSector(pos.x, pos.y, sec);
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
                        findSector(pos.x, pos.y, sec);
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

    if (world.coop)
        for (int room : trapRooms()) world.rooms[room].trap = true;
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
            if (world.coop && DUKE && s.picnum == RESPAWN && s.pal && bossTile(s.hitag) && s.statnum == STAT_FX)
            {
                world.ambushes.push_back(s.xyz);
                ++world.miniBosses;
            }
            if (!s.xrepeat || (s.cstat & 32768)) continue;
            if ((bossTile(s.picnum) || s.picnum == BOSS1STAYPUT) && s.extra > 0 && shrinkableEnemy(s) && !shrunkEnemy(s) && !spentLord(s)) ++world.miniBosses;
            if (DUKE && (s.picnum == COMMANDER || s.picnum == COMMANDERSTAYPUT) && s.extra > 0 && !shrunkEnemy(s)) ++world.commanders;
            bool const button = exitButton(s) && !actor[i].t_data[0];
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
                bool const bossGate = std::find(bossTags.begin(), bossTags.end(), s.lotag) != bossTags.end();
                bool const shutAgain = bossGate || selfClosingDoorShut(s.lotag);
                if (gate == GateUse::Ordinary) priority = gatePriority(world, s, hops, gate);
                else priority = gate == GateUse::AwaitTrain ? 60000 : 18000;
                // A plate on the way can shut it right after the switch has
                // opened it. The boss has to go, so open it as often as it takes.
                if (bossGate && !puzzle && gate == GateUse::Ordinary)
                {
                    priority = std::max(priority, 62000);
                    latching = false;
                }
                if (priority < 0) continue;
                if (DUKE && world.coop && !puzzle && gate == GateUse::Ordinary && airlock(world, s.lotag)) latching = false;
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
                        // A master switch can open the sector it lies in, but only once.
                        if (DUKE && world.coop)
                            for (int j = headspritestat[STAT_STANDABLE]; j >= 0; j = nextspritestat[j])
                                operates |= sprite[j].picnum == MASTERSWITCH && sprite[j].lotag == s.lotag && !sprite[j].yvel
                                    && validSector(sprite[j].sectnum) && sector[sprite[j].sectnum].lotag;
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
                    }) || (DUKE && world.coop && shutDoor(s.lotag));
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
                    findSector(eye.x, eye.y, sec);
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
            for (int n = checked ? button ? -42 : -84 : 0; n < 18; ++n)
            {
                static int constexpr Reach[] = { 512, 320, 192, -512, -320, -192 };
                static int constexpr Aside[] = { 0, 64, -64, 128, -128, 192, -192 };
                // First look for a spot that works and has enough room, then for one
                // that works, then for any spot in sight.
                int const spot = n < -42 ? n + 84 : n < 0 ? n + 42 : n;
                int const reach = Reach[spot % 6], aside = Aside[spot / 6];
                int const x = s.x + mulscale14(reach, sintable[(s.ang + 512) & 2047]) - mulscale14(aside, sintable[s.ang & 2047]);
                int const y = s.y + mulscale14(reach, sintable[s.ang & 2047]) + mulscale14(aside, sintable[(s.ang + 512) & 2047]);
                int16_t dest = s.sectnum;
                findSector(x, y, dest);
                int const z = s.z - 1;
                if (!validSector(dest) || !cansee(x, y, z, dest, s.x, s.y, z, s.sectnum)) continue;
                if (n < 0 && !(button ? works(x, y, dest) : usable(x, y, dest))) continue;
                vec3_t const stand{ x, y, getflorzofslope(dest, x, y) - world.height };
                if (n < -42 && (!hasStandingRoom(stand, dest) || occupiedByProp(stand))) continue;
                sec = dest;
                pos = { x, y, getflorzofslope(sec, x, y) - world.height };
                break;
            }
            // A control high up on a wall may be worked from a ledge across the gap.
            if (checked && !button && int64_t(pos.z) - s.z > (96 << 8))
                for (int n = 0; n < 35; ++n)
                {
                    static int constexpr Reach[] = { 640, 768, 896, 1024, 1152 };
                    static int constexpr Aside[] = { 0, 96, -96, 192, -192, 288, -288 };
                    int const reach = Reach[n % 5], aside = Aside[n / 5];
                    vec3_t spot{ s.x + mulscale14(reach, sintable[(s.ang + 512) & 2047]) - mulscale14(aside, sintable[s.ang & 2047]),
                                 s.y + mulscale14(reach, sintable[s.ang & 2047]) + mulscale14(aside, sintable[(s.ang + 512) & 2047]), 0 };
                    int16_t dest = s.sectnum;
                    findSector(spot.x, spot.y, dest);
                    if (!validSector(dest) || distance(spot, s.xyz) > 1200.) continue;
                    spot.z = getflorzofslope(dest, spot.x, spot.y) - world.height;
                    if (std::abs(int64_t(spot.z) - s.z) > (64 << 8) || !usable(spot.x, spot.y, dest) || !hasStandingRoom(spot, dest)) continue;
                    sec = dest;
                    pos = spot;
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
                                         latching && gate == GateUse::Ordinary,
                                         world.coop && latching && gate == GateUse::Ordinary && selfClosingDoorShut(s.lotag) });
            world.objectives.back().slow = button && s.picnum == NUKEBUTTON;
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
                findSector(pos.x, pos.y, sec);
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

// Players and monsters who happen to stand on a bridge are not a part of it.
class Bystanders
{
public:
    Bystanders()
    {
        for (int status : { STAT_PLAYER, STAT_ACTOR, STAT_ZOMBIEACTOR })
            for (int i = headspritestat[status]; i >= 0; i = nextspritestat[i])
                if ((sprite[i].cstat & CSTAT_SPRITE_BLOCK) && (sprite[i].picnum == APLAYER || enemySprite(sprite[i])))
                {
                    blocking.push_back(i);
                    sprite[i].cstat &= ~CSTAT_SPRITE_BLOCK;
                }
    }
    ~Bystanders() { for (int i : blocking) sprite[i].cstat |= CSTAT_SPRITE_BLOCK; }
    Bystanders(Bystanders const&) = delete;
    Bystanders& operator=(Bystanders const&) = delete;

private:
    std::vector<int> blocking;
};

// Floor sprites can carry a walkway across a sector whose own floor is far
// below it. Probe the projected end of each plank along the wall.
void addSpriteBridges(Snapshot& world)
{
    Bystanders const ignored;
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
                // A duct made of sprites or the room behind it may only leave
                // room to crawl.
                bool joined = false;
                for (int height : { world.height, Crouched })
                {
                    auto const point = [&](int offset) -> vec3_t {
                        return { int(a.x + x * t + y * offset / length), int(a.y + y * t - x * offset / length), s.z - height };
                    };
                    vec3_t const deck = point(-192);
                    if (!inside_p(deck.x, deck.y, n)) break;
                    int32_t cz, ch, fz, fh;
                    vec3_t body = deck;
                    getzrange(&body, n, &cz, &ch, &fz, &fh, 4, CLIPMASK0);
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
                        joined = true;
                        break;
                    }
                    if (joined) break;
                }
            }
        }
        for (auto& end : ends)
            if (!end.crawl) end.host = n, landings.push_back(end);
        // Keep a through route even if the sector under the walkway was
        // already visited on the way here. Only join continuous spans.
        std::vector<bool> low(ends.size());
        for (auto const& a : ends)
        {
            low[&a - ends.data()] = a.crawl;
            for (auto const& b : ends)
            {
                if (&a == &b) break;
                // The roof of a tunnel made of sprites can have holes.
                auto const eyes = [&](bool crawl) { return crawl ? Crouched : world.height; };
                int const surface = a.deck.z + eyes(a.crawl);
                if (b.sector == a.sector || surface != b.deck.z + eyes(b.crawl)) continue;
                double const span = distance(a.deck, b.deck);
                if (span > 8192. || !visible({ a.deck.x, a.deck.y, surface - Crouched }, n, { b.deck.x, b.deck.y, surface - Crouched }, n)) continue;
                int const steps = int(span / 160.) + 1;
                bool supported = true, crawl = a.crawl || b.crawl;
                double hole = 0.;
                for (int step = 1; step < steps; ++step)
                {
                    vec3_t pos{ a.deck.x + (b.deck.x - a.deck.x) * step / steps,
                                a.deck.y + (b.deck.y - a.deck.y) * step / steps, surface - eyes(crawl) };
                    int32_t cz, ch, fz, fh;
                    getzrange(&pos, n, &cz, &ch, &fz, &fh, 4, CLIPMASK0);
                    if (!crawl && cz > pos.z - (4 << 8))
                    {
                        crawl = true;
                        pos.z = surface - Crouched;
                        getzrange(&pos, n, &cz, &ch, &fz, &fh, 4, CLIPMASK0);
                    }
                    if (fz == surface && cz <= pos.z - (4 << 8))
                    {
                        hole = 0.;
                        continue;
                    }
                    // A bot which runs fast enough gets over the hole left by a broken grate.
                    if (cz <= pos.z - (4 << 8)) getzrange(&pos, n, &cz, &ch, &fz, &fh, 163, CLIPMASK0);
                    else hole = Unreachable;
                    if (fz != surface) hole += span / steps;
                    if (hole > LongestHole)
                    {
                        supported = false;
                        break;
                    }
                }
                if (!supported) continue;
                world.rooms[a.sector].portals.push_back({ a.deck, b.point, b.sector, 0,
                    wall[a.wallNum].nextwall, -1, Passage::Bridge, false, false });
                world.rooms[a.sector].portals.back().crawl = crawl;
                world.rooms[b.sector].portals.push_back({ b.deck, a.point, a.sector, 0,
                    wall[b.wallNum].nextwall, -1, Passage::Bridge, false, false });
                world.rooms[b.sector].portals.back().crawl = crawl;
                if (crawl) low[&a - ends.data()] = low[&b - ends.data()] = true;
            }
        }
        for (size_t i = 0; i < ends.size(); ++i)
        {
            auto const& end = ends[i];
            world.rooms[n].portals.push_back({ end.point, end.point, end.sector, 0, end.wallNum, -1, Passage::Bridge, false, false });
            world.rooms[n].portals.back().crawl = low[i];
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
        // Is there another way up there than out of the water?
        auto const accessible = [&](int bank) {
            auto const& ways = world.rooms[bank].portals;
            return std::any_of(ways.begin(), ways.end(), [&](Portal const& way) {
                return way.passage == Passage::Walk && way.destination != n && !world.rooms[way.destination].shallow
                    && !world.rooms[way.destination].water && way.rise >= -HighestJump; });
        };
        for (auto const& a : lips)
            for (auto const& b : lips)
            {
                if (a.room == b.room) continue;
                // A bank too high to climb from the water may be within
                // reach of a rock or a lower bank.
                int const climb = dry ? HighestJump : WaterClimb;
                bool const highBank = (water || dry) && !a.across && !b.across && b.height > climb
                    && (a.height <= climb || (water && accessible(a.room)));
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

// A ceiling which crushes those below it, already on its way or set off by a
// master switch counting down. When will it be too low to stand under?
int closingTicks(Snapshot const& world, int effector)
{
    auto const& effect = sprite[effector];
    auto const& sec = sector[effect.sectnum];
    int wait = actor[effector].t_data[0] == 1 ? 0 : INT32_MAX;
    for (int i = headspritesect[effect.sectnum]; i >= 0; i = nextspritesect[i])
        if (sprite[i].picnum == MASTERSWITCH && sprite[i].statnum == STAT_STANDABLE && sprite[i].yvel == 1)
            wait = std::min(wait, std::max(0, int(sprite[i].hitag)));
    if (wait == INT32_MAX) return wait;
    return wait + int(std::max<int64_t>(0, int64_t(sec.floorz) - sec.ceilingz - world.height) / std::max(1, int(effect.yvel)));
}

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
        for (int s = headspritesect[n]; s >= 0; s = nextspritesect[s])
            room.shuts |= sprite[s].statnum == STAT_EFFECTOR && sprite[s].lotag == SE_10_DOOR_AUTO_CLOSE;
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
            if (world.duke && world.coop && effect.lotag == SE_0_ROTATING_SECTOR && effectSector.lotag != ST_30_ROTATE_RISE_BRIDGE
                && E_SpriteIsValid(effect.owner) && actor[effect.owner].t_data[0] == 1)
            {
                effectRoom.turn = (sprite[effect.owner].ang > 1024 ? -1 : 1) * (effectSector.extra >> 3) * std::acos(-1.) / 1024.;
                effectRoom.pivot = sprite[effect.owner].xy;
            }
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
            if (effect.lotag == SE_32_CEILING_RISE_FALL)
            {
                room.ceilingTravel = int64_t(target) - sec.ceilingz;
                if (world.coop && int64_t(sec.floorz) - target < world.height) room.closing = closingTicks(world, i);
            }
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
        if (world.coop && (sec.lotag & 0xff) == ST_22_SPLITTING_DOOR)
        {
            // One switch may work the doors at both ends of an airlock.
            int const floor = nextsectorneighborz(n, sec.floorz, 1, 1), ceiling = nextsectorneighborz(n, sec.ceilingz, -1, -1);
            if (room.activatorTag && !(sec.lotag & 0x8000) && !room.moving && validSector(floor) && validSector(ceiling))
            {
                room.floorTravel = int64_t(sector[floor].floorz) - sec.floorz;
                room.ceilingTravel = int64_t(sector[ceiling].ceilingz) - sec.ceilingz;
            }
            continue;
        }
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
                // A door which opens just far enough to duck through will do.
                if (std::min(fromFz, toFz) - std::max(raisedCeiling, int64_t(toCz)) >= (world.coop ? std::min(world.height, 30 << 8) : world.height))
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
            // Jumping up into a low window only works out if the ceiling keeps
            // the head of the player at the right height.
            bool const guided = world.duke && opening >= (30 << 8) && fromCz >= toCz - (4 << 8);
            if (world.coop && !(room.water && next.water) && !door && !guided && opening < (38 << 8) && fromFz - toFz > (20 << 8) && fromFz - toFz <= JumpRise) continue;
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
                        && (sprite[ch & 0x3fff].picnum == APLAYER || enemySprite(sprite[ch & 0x3fff]));
                    room.portals.back().covered = !body && cz > toFz - world.height;
                }
            }
            // A switch can lower a blocking wall sprite into the floor.
            // Compare the panel to the opening, including its current height.
            int64_t lowering = next.floorTravel;
            if (world.duke && ((tag & 0x80ff) == ST_16_PLATFORM_DOWN || (tag & 0x80ff) == ST_17_PLATFORM_UP) && next.activatorTag && !next.moving)
            {
                int const landing = nextsectorneighborz(a.nextsector, sector[a.nextsector].floorz, 1, 1);
                if (validSector(landing)) lowering = int64_t(sector[landing].floorz) - sector[a.nextsector].floorz;
            }
            if (world.coop && !door && next.activatorTag && lowering > 0)
                for (int i = headspritesect[a.nextsector]; i >= 0; i = nextspritesect[i])
                {
                    auto const& panel = sprite[i];
                    if (!(panel.cstat & CSTAT_SPRITE_BLOCK)
                        || (panel.cstat & CSTAT_SPRITE_ALIGNMENT_MASK) != CSTAT_SPRITE_ALIGNMENT_WALL
                        || panel.lotag == next.activatorTag) continue;
                    // Two panels side by side can bar a wide opening.
                    double const angle = panel.ang * fPI / 1024., aside = double(point.x) - panel.x, across = double(point.y) - panel.y;
                    if (distance(point, panel.xyz) > 256.
                        && (std::abs(aside * std::cos(angle) + across * std::sin(angle)) > 256.
                            || std::abs(across * std::cos(angle) - aside * std::sin(angle)) > tilesiz[panel.picnum].x * panel.xrepeat / 8. + 64.)) continue;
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
                if (a.lotag <= 0 || switchTile(a.picnum) != 0
                    || std::find(controlTags.begin(), controlTags.end(), a.lotag) == controlTags.end()
                    || G_CheckActivatorMotion(a.lotag)) continue;
                auto const& b = wall[a.point2];
                vec3_t aim{ int((int64_t(a.x) + b.x) / 2), int((int64_t(a.y) + b.y) / 2), sec.floorz - world.height };
                double const width = std::hypot(double(a.x) - b.x, double(a.y) - b.y);
                if (width < 1.) continue;
                // The switch may also be on top of a console or behind a sill.
                for (int away = 256; away <= 640; away += 96)
                {
                    vec3_t pos{ aim.x + int((double(a.y) - b.y) * away / width),
                                aim.y + int((double(b.x) - a.x) * away / width), aim.z };
                    int16_t from = n;
                    if (!inside_p(pos.x, pos.y, n))
                    {
                        updatesector(pos.x, pos.y, &from);
                        if (!validSector(from) || int64_t(sector[from].floorz) - sector[from].ceilingz < world.height) continue;
                        pos.z = aim.z = sector[from].floorz - world.height;
                        if (!cansee(pos.x, pos.y, pos.z, from, aim.x, aim.y, aim.z, n)) continue;
                    }
                    else if (away > 256) break;
                    world.objectives.push_back({ pos, aim, from, MAXSPRITES + w, a.lotag, 0,
                                                 Task::Switch, 30000, GateUse::WallSwitch });
                    break;
                }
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
        else if (lotag == 0)
        {
            passage = Passage::Transport;
            world.rooms[src.sectnum].warpPad = true;
        }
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
// Where the monsters have been during the last few ticks.
struct Trail
{
    std::array<vec3_t, 6> spots{};
    uint32_t since = 0, last = 0;
};
std::vector<Trail> trails(MAXSPRITES);

void trackMonsters()
{
    for (int i = headspritestat[STAT_ACTOR]; i >= 0; i = nextspritestat[i])
    {
        if (!A_CheckEnemySprite(&sprite[i])) continue;
        auto& trail = trails[i];
        if (trail.last + 1 != currentTick) trail.since = currentTick;
        trail.last = currentTick;
        trail.spots[currentTick % trail.spots.size()] = sprite[i].xyz;
    }
}

// A monster often runs against a wall or turns on the spot, whatever speed it
// claims to have, and it changes course all the time. Half of the way which it
// really made comes closest to where it is going to be.
vec3_t drift(int i)
{
    auto const& trail = trails[i];
    int const ticks = std::min(int(trail.last - trail.since), int(trail.spots.size()) - 1);
    if (currentTick - trail.last > 1 || ticks <= 0) return {};
    auto const& now = trail.spots[trail.last % trail.spots.size()];
    auto const& before = trail.spots[(trail.last - ticks) % trail.spots.size()];
    if (distance(now, before) > 600. * ticks) return {}; // A transporter.
    return { (now.x - before.x) / (2 * ticks), (now.y - before.y) / (2 * ticks), (now.z - before.z) / (2 * ticks) };
}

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
    if ((s.cstat & 49) != 1 || s.picnum == APLAYER || s.picnum == TRIPBOMB || enemySprite(s)) return {};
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
void observeBends(Layout& layout, int sectorNum, int z, int step, bool repeatedCrossing, bool unsupported, bool flying = false)
{
    auto const& sec = sector[sectorNum];
    if (sec.wallnum > 160) return;
    for (int w = sec.wallptr, end = w + sec.wallnum; w < end; ++w)
    {
        auto const& a = wall[w];
        auto const& b = wall[a.point2];
        auto const& c = wall[b.point2];
        bool blocking = !validSector(a.nextsector) || (a.cstat & 1), raised = false;
        if (!blocking && flying)
        {
            int const mx = int((int64_t(a.x) + b.x) / 2), my = int((int64_t(a.y) + b.y) / 2);
            blocking = getflorzofslope(a.nextsector, mx, my) - z < step || z - getceilzofslope(a.nextsector, mx, my) < (4 << 8);
        }
        else if (!blocking)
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

// The leaf of a door which is swinging open will soon stand elsewhere. Don't
// walk into the pocket behind it.
void addOpeningLeaves(Layout& layout, int sectorNum, vec3_t const& pos)
{
    for (int i = headspritestat[STAT_EFFECTOR]; i >= 0; i = nextspritestat[i])
    {
        auto const& s = sprite[i];
        int const turned = actor[i].t_data[4], turn = (s.yvel >> 3) * actor[i].t_data[3];
        if (s.lotag != SE_11_SWINGING_DOOR || !turned || !turn || !validSector(s.sectnum) || distance(pos, s.xyz) > 6000.) continue;
        auto const& door = sector[s.sectnum];
        if ((door.lotag & 0x80ff) != (0x8000 | ST_23_SWINGING_DOOR) || wall[door.wallptr].nextsector != sectorNum) continue;
        // It stops after a quarter turn.
        int const left = turn > 0 ? 512 - turned : -511 - turned;
        double const c = sintable[(left + 512) & 2047] / 16384., d = sintable[left & 2047] / 16384.;
        auto const later = [&](int w) {
            double const x = double(wall[w].x) - s.x, y = double(wall[w].y) - s.y;
            return vec3_t{ int(s.x + x*c - y*d), int(s.y + x*d + y*c), 0 };
        };
        Layout leaf;
        vec3_t middle{ 0, 0, 0 };
        for (int w = door.wallptr, end = w + door.wallnum; w < end; ++w)
        {
            auto const a = later(w);
            middle.x += a.x / door.wallnum, middle.y += a.y / door.wallnum;
            leaf.outline.push_back({ a, later(wall[w].point2), -1, true, true });
        }
        // Too late if it already swings towards the player.
        if (std::any_of(leaf.outline.begin(), leaf.outline.end(), [&](Boundary const& line) { return touchesBody(line, pos, 200.); })) continue;
        layout.outline.insert(layout.outline.end(), leaf.outline.begin(), leaf.outline.end());
        for (auto const& line : leaf.outline)
            for (int const inset : { 264, 196 })
            {
                double const x = double(line.a.x) - middle.x, y = double(line.a.y) - middle.y;
                int const px = line.a.x + (x < 0. ? -inset : inset), py = line.a.y + (y < 0. ? -inset : inset);
                if (!inside_p(px, py, sectorNum)) continue;
                layout.bends.push_back({ px, py, pos.z });
                break;
            }
    }
}

// A straight line which leaves the room halfway may end at a wall next door.
void observeBeyond(BotState& bot, int step)
{
    constexpr size_t Most = 400;
    std::vector<int> seen{ bot.sector };
    for (auto const& line : bot.outline)
    {
        if (line.blocking || line.wallNum < 0 || !validSector(wall[line.wallNum].nextsector)) continue;
        int const next = wall[line.wallNum].nextsector;
        if (std::find(seen.begin(), seen.end(), next) != seen.end()) continue;
        seen.push_back(next);
        for (int w = sector[next].wallptr, end = w + sector[next].wallnum; w < end && bot.beyond.size() < Most; ++w)
        {
            auto const& a = wall[w];
            auto const& b = wall[a.point2];
            if (a.nextsector == bot.sector) continue;
            if (validSector(a.nextsector) && !(a.cstat & 1))
            {
                int const mx = int((int64_t(a.x) + b.x) / 2), my = int((int64_t(a.y) + b.y) / 2);
                int const floor = getflorzofslope(a.nextsector, mx, my), ceiling = getceilzofslope(a.nextsector, mx, my);
                int const here = getflorzofslope(next, mx, my);
                if (here - floor <= step && std::min(floor, here) - std::max(ceiling, getceilzofslope(next, mx, my)) >= PHEIGHT)
                {
                    // Open, but nobody knows what comes after that.
                    bot.beyond.push_back({ { a.x, a.y, 0 }, { b.x, b.y, 0 }, next, true });
                    continue;
                }
            }
            bot.beyond.push_back({ { a.x, a.y, 0 }, { b.x, b.y, 0 }, next });
        }
    }
}

// Furniture and whatever hangs from the ceiling at head height bars the way as well.
void addProps(Layout& layout, int sectorNum, vec3_t const& pos, int step)
{
    int found = 0;
    for (int i = headspritesect[sectorNum]; i >= 0 && found < 12; i = nextspritesect[i])
    {
        auto const& s = sprite[i];
        if ((s.cstat & 49) != 1 || s.picnum == APLAYER || s.picnum == TRIPBOMB || s.xvel || enemySprite(s) || distance(pos, s.xyz) > 3000.) continue;
        int32_t height = 0;
        int const bottom = s.z + spriteheightofs(i, &height, 1);
        if (pos.z <= bottom - height - step || pos.z >= bottom + (4 << 8)) continue;
        ++found;
        int const half = 4 * s.clipdist, around = half + 196;
        vec3_t const corners[] = { { s.x - half, s.y - half, 0 }, { s.x + half, s.y - half, 0 }, { s.x + half, s.y + half, 0 }, { s.x - half, s.y + half, 0 } };
        for (int c = 0; c < 4; ++c) layout.outline.push_back({ corners[c], corners[(c + 1) & 3], -1, true, false });
        for (int c = 0; c < 4; ++c)
        {
            vec3_t const bend{ s.x + (c == 0 || c == 3 ? -around : around), s.y + (c < 2 ? -around : around), pos.z };
            if (inside_p(bend.x, bend.y, sectorNum)) layout.bends.push_back(bend);
        }
    }
}

// The windows of a train car leave a thin rim around it which nobody can reach.
bool carWindow(Portal const& edge)
{
    if (edge.id < 0 || edge.id >= numwalls || !validSector(wall[edge.id].nextsector)) return false;
    int const inside = sectorofwall(edge.id);
    if (!validSector(inside)) return false;
    bool const outward = sector[inside].lotag == ST_31_TWO_WAY_TRAIN;
    int const car = outward ? inside : wall[edge.id].nextsector;
    if (sector[car].lotag != ST_31_TWO_WAY_TRAIN) return false;
    auto const& a = wall[edge.id];
    auto const& b = wall[a.point2];
    double const x = double(b.x) - a.x, y = double(b.y) - a.y, length = std::hypot(x, y);
    if (length < 1.) return false;
    // The inside of a sector lies to the right of its walls.
    double const depth = (outward ? 100. : -100.) / length;
    return !inside_p(int((double(a.x) + b.x) / 2 - y * depth), int((double(a.y) + b.y) / 2 + x * depth), car);
}

// Rotating walls can close the gap to the next corner while the sectors
// remain connected. Let routes test the room at the current angle.
void addLayouts(Snapshot& world)
{
    if (world.coop && DUKE)
        for (auto& room : world.rooms)
            if (std::any_of(room.portals.begin(), room.portals.end(), [&](Portal const& edge) { return room.train >= 0 || world.rooms[edge.destination].train >= 0; }))
                room.portals.erase(std::remove_if(room.portals.begin(), room.portals.end(), carWindow), room.portals.end());
    for (int n = 0; n < numsectors; ++n)
    {
        auto& room = world.rooms[n];
        // A train at rest fills most of its tunnel. Only its doors lead out.
        bool const track = world.coop && DUKE && std::any_of(room.portals.begin(), room.portals.end(), [&](Portal const& portal) {
            auto const& next = world.rooms[portal.destination];
            return next.train >= 0 && !next.moving; });
        if (room.rotating || room.moving || room.water || room.sweptNow || (!room.swept && !track && std::none_of(room.portals.begin(), room.portals.end(), [&](Portal const& portal) {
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
            if (track && validSector(beyond) && world.rooms[beyond].train >= 0) line.blocking = true;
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
        room.track = track;
        room.layout = int(world.layouts.size());
        world.layouts.push_back(std::move(layout));
    }
}

std::shared_ptr<BossGround const> bossGround;

// Explore the ground around the player, then let the boss stand everywhere on it.
std::shared_ptr<BossGround const> exploreBossGround(vec3_t const& start, int startSector)
{
    constexpr int Cell = BossGround::Cell, Limit = 4000, Side = 125;
    constexpr double Reach = 2600.;
    constexpr int Hall = 500; // So many cells leave enough room to run in circles.
    struct Node { vec3_t pos; int16_t sector; int column, row; std::array<int, 4> links; bool explored; };
    std::vector<Node> nodes;
    std::vector<int> index(Side * Side, -1);
    auto ground = std::make_shared<BossGround>();
    ground->level = ud.volume_number * 64 + ud.level_number;
    ground->width = ground->height = Side;
    ground->x = start.x - Side / 2 * Cell - Cell / 2;
    ground->y = start.y - Side / 2 * Cell - Cell / 2;
    nodes.push_back({ { start.x, start.y, getflorzofslope(startSector, start.x, start.y) }, int16_t(startSector), Side / 2, Side / 2, { -1, -1, -1, -1 }, false });
    index[Side / 2 * Side + Side / 2] = 0;
    for (size_t n = 0; n < nodes.size() && n < size_t(Limit); ++n)
    {
        bool edge = false;
        for (int d = 0; d < 4; ++d)
        {
            Node const node = nodes[n];
            if (node.links[d] >= 0) continue;
            int const column = node.column + Across[d], row = node.row + Along[d];
            if (column < 0 || row < 0 || column >= Side || row >= Side)
            {
                edge = true;
                continue;
            }
            vec3_t to{ node.pos.x + Across[d] * Cell, node.pos.y + Along[d] * Cell, 0 };
            int16_t there = node.sector;
            // Running into a door which has closed again means the end. Even a
            // thin one lies between two cells.
            bool door = false;
            for (int k = 1; k <= 4 && validSector(there) && !door; ++k)
            {
                updatesector(node.pos.x + Across[d] * Cell * k / 4, node.pos.y + Along[d] * Cell * k / 4, &there);
                int const kind = validSector(there) && there != startSector ? sector[there].lotag & 255 : 0;
                door = kind == ST_9_SLIDING_ST_DOOR || kind == ST_20_CEILING_DOOR || kind == ST_21_FLOOR_DOOR
                    || kind == ST_22_SPLITTING_DOOR || kind == ST_23_SWINGING_DOOR || kind == ST_25_SLIDING_DOOR;
            }
            if (door || !validSector(there)) continue;
            to.z = getflorzofslope(there, to.x, to.y);
            // A trench is no obstacle, neither for a player nor for the boss.
            if (std::abs(to.z - node.pos.z) > JumpRise || to.z - getceilzofslope(there, to.x, to.y) < PHEIGHT + (4 << 8)) continue;
            vec3_t at{ node.pos.x, node.pos.y, std::min(node.pos.z, to.z) - PHEIGHT };
            int16_t end = node.sector;
            // Only walls count. Whoever stands around there won't stay.
            clipmove(&at, &end, (to.x - at.x) * 16384, (to.y - at.y) * 16384, 164, 4 << 8, 20 << 8, 1);
            if (distance(at, to) > 60.) continue;
            int& known = index[row * Side + column];
            if (known < 0)
            {
                known = int(nodes.size());
                nodes.push_back({ to, there, column, row, { -1, -1, -1, -1 }, false });
            }
            else if (std::abs(nodes[known].pos.z - to.z) > JumpRise) continue;
            nodes[n].links[d] = known;
            nodes[known].links[(d + 2) & 3] = int(n);
        }
        nodes[n].explored = !edge;
    }
    ground->size = int(nodes.size());
    std::vector<bool> trapped(nodes.size());
    std::vector<int> part(nodes.size()), queue;
    for (auto const& boss : nodes)
    {
        if ((boss.column | boss.row) & 1) continue;
        std::fill(part.begin(), part.end(), -1);
        for (size_t n = 0; n < nodes.size(); ++n)
            if (distance(nodes[n].pos, boss.pos) < Reach) part[n] = -2;
        std::vector<int> sizes;
        for (size_t root = 0; root < nodes.size(); ++root)
        {
            if (part[root] != -1) continue;
            int const id = int(sizes.size());
            sizes.push_back(0);
            queue.assign(1, int(root));
            part[root] = id;
            while (!queue.empty())
            {
                auto const& node = nodes[queue.back()];
                queue.pop_back();
                // Nobody knows how it goes on from the edge of the known ground.
                sizes[id] += node.explored ? 1 : Limit;
                for (int const next : node.links)
                    if (next >= 0 && part[next] == -1) part[next] = id, queue.push_back(next);
            }
        }
        if (sizes.size() < 2) continue;
        int const most = *std::max_element(sizes.begin(), sizes.end());
        for (size_t n = 0; n < nodes.size(); ++n)
            if (part[n] >= 0 && sizes[part[n]] < std::min(most, Hall)) trapped[n] = true;
    }
    std::vector<int> way(nodes.size(), -1);
    queue.clear();
    for (size_t n = 0; n < nodes.size(); ++n)
        if (!trapped[n]) way[n] = 0, queue.push_back(int(n));
    // Without much room anywhere there is nothing to choose from.
    if (queue.size() * 3 < nodes.size()) return ground;
    for (size_t i = 0; i < queue.size(); ++i)
        for (int const next : nodes[queue[i]].links)
            if (next >= 0 && way[next] < 0) way[next] = way[queue[i]] + Cell, queue.push_back(next);
    ground->exits.assign(Side * Side, -1);
    ground->ways.assign(Side * Side, 0);
    for (size_t n = 0; n < nodes.size(); ++n)
    {
        size_t const cell = nodes[n].row * Side + nodes[n].column;
        ground->exits[cell] = way[n];
        for (int d = 0; d < 4; ++d)
            if (nodes[n].links[d] >= 0) ground->ways[cell] |= 1 << d;
    }
    return ground;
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
        // Above a pit it is no blade, but a way across.
        world.rooms[effect.sectnum].blade = !world.rooms[around].severeHazard;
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
            carousel.walls.push_back({ { a.x, a.y, 0 }, { b.x, b.y, 0 }, next });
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

bool walkTo(DukePlayer_t const& p, vec3_t const& from, int fromSector, vec3_t& spot, int16_t& sectorNum, bool wade);
int footing(DukePlayer_t const& p, vec3_t pos, int sectorNum, int width = 32);

// Can bullets reach any part of someone standing over there? They spread, and a
// body is a lot wider than an eye.
bool inLineOfFire(vec3_t const& spot, int sectorNum, Threat const& enemy)
{
    constexpr double HalfWidth = 220.;
    vec3_t muzzle{ enemy.pos.x, enemy.pos.y, enemy.pos.z - (7 << 8) };
    // All but the commanders carry their gun in the right hand. Next to a
    // corner this makes a big difference on the other side of it.
    int const facing = direction(enemy.pos, spot);
    if (DUKE && !enemy.commander)
    {
        muzzle.x += sintable[(facing + 1024 + 96) & 2047] >> 7;
        muzzle.y += sintable[(facing + 512 + 96) & 2047] >> 7;
    }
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

// A battlelord which has been shrunk never recovers from that. Even back at its
// full size it neither fires nor gets in the way, and nothing hits it any more.
bool spentLord(spritetype const& s)
{
    return s.pal && bossTile(s.picnum) && !(s.cstat & (CSTAT_SPRITE_BLOCK | CSTAT_SPRITE_BLOCK_HITSCAN));
}

bool smallLord(int i)
{
    auto const& s = sprite[i];
    return DUKE && s.pal && (bossTile(s.picnum) || s.picnum == BOSS1STAYPUT) && s.extra > 0 && !shrunkEnemy(s) && !shrinkingEnemy(i) && !spentLord(s);
}

// Which part of a big body shows from over there? Returns its width.
double exposedEdge(vec3_t const& eye, int sectorNum, Threat const& enemy, vec3_t& aim)
{
    constexpr int Step = 40;
    auto const& s = sprite[enemy.id];
    // Bullets hit a little less than the whole picture.
    int const reach = int(tilesiz[s.picnum].x * s.xrepeat / 11.31 * .87) / Step * Step;
    double const range = std::max(1., distance(eye, enemy.pos));
    double const x = (double(enemy.pos.x) - eye.x) / range, y = (double(enemy.pos.y) - eye.y) / range;
    int widest = 0, since = 0;
    bool open = false;
    for (int side = -reach; side <= reach + Step; side += Step)
    {
        vec3_t const part{ int(enemy.pos.x - y * side), int(enemy.pos.y + x * side), enemy.pos.z };
        int16_t partSector = int16_t(enemy.sector);
        if (side <= reach) updatesector(part.x, part.y, &partSector);
        bool seen = side <= reach && partSector >= 0 && visible(eye, sectorNum, part, partSector);
        if (seen)
        {
            // Some of what the eyes see through stops bullets.
            hitdata_t hit{};
            hitscan(&eye, int16_t(sectorNum), part.x - eye.x, part.y - eye.y, part.z - eye.z, &hit, CLIPMASK1);
            seen = hit.sprite == enemy.id;
        }
        if (seen && !open) since = side;
        if (!seen && open && side - Step - since > widest)
        {
            widest = side - Step - since;
            double const middle = since + widest / 2.;
            aim = { int(enemy.pos.x - y * middle), int(enemy.pos.y + x * middle), enemy.pos.z };
        }
        open = seen;
    }
    return widest;
}

// A small battlelord is a lot wider than the player, and carries its gun on one
// side. Far enough behind a corner there are places from where the edge of its
// body can be hit, while none of its bullets get past that corner.
bool findStand(Snapshot const& world, BotState const& bot, DukePlayer_t const& p, std::vector<Threat const*> const& gunners, Threat const& foe, vec3_t& stand)
{
    constexpr double Width = 80., Nearest = 700., Farthest = 5000., Restless = 2500.;
    constexpr int Directions = 24;
    auto const rate = [&](vec3_t const& spot, int sectorNum) {
        double const range = distance(spot, foe.pos);
        if (range < Nearest || range > Farthest) return Unreachable;
        if (std::any_of(gunners.begin(), gunners.end(), [&](Threat const* enemy) { return inLineOfFire(spot, sectorNum, *enemy); })) return Unreachable;
        vec3_t aim{};
        double const width = exposedEdge(spot, sectorNum, foe, aim);
        if (width < Width) return Unreachable;
        // It only stays where it is as long as the player is close.
        double const apart = std::abs(double(spot.x) - foe.pos.x) + std::abs(double(spot.y) - foe.pos.y);
        return distance(bot.pos, spot) - width + (apart > Restless ? 500. : 0.);
    };
    // Don't change places without need.
    if (stand.x || stand.y)
    {
        vec3_t spot = stand;
        int16_t sectorNum = -1;
        if (walkTo(p, bot.pos, bot.sector, spot, sectorNum) && validSector(sectorNum) && rate(stand, sectorNum) < Unreachable) return true;
    }
    double best = rate(bot.pos, bot.sector);
    if (best < Unreachable) stand = bot.pos;
    // The own body isn't in the way over there.
    auto& body = sprite[p.i];
    auto const cstat = body.cstat;
    for (int run : { 200, 400, 650, 950, 1300, 1700, 2200 })
    {
        if (run - 700. > best) break;
        for (int i = 0; i < Directions; ++i)
        {
            int const angle = i * 2048 / Directions;
            vec3_t spot{ bot.pos.x + mulscale14(run, sintable[(angle + 512) & 2047]), bot.pos.y + mulscale14(run, sintable[angle]), bot.pos.z };
            int16_t sectorNum = int16_t(bot.sector);
            if (!walkTo(p, bot.pos, bot.sector, spot, sectorNum) || !validSector(sectorNum)
                || (world.rooms[sectorNum].damaging && !world.rooms[sectorNum].onDeck(spot, world.height))) continue;
            body.cstat = 0;
            double cost = rate(spot, sectorNum);
            body.cstat = cstat;
            if (cost >= best) continue;
            // Getting there takes a while as well.
            vec3_t const half{ (bot.pos.x + spot.x) / 2, (bot.pos.y + spot.y) / 2, (bot.pos.z + spot.z) / 2 };
            int16_t halfSector = int16_t(bot.sector);
            updatesector(half.x, half.y, &halfSector);
            if (halfSector < 0 || inLineOfFire(half, halfSector, foe)) cost += run;
            if (cost >= best) continue;
            best = cost;
            stand = spot;
        }
    }
    return best < Unreachable;
}

// Where on its way does a small battlelord which hasn't noticed the bot yet
// come into view? Returns the distance to that place.
double findExposure(BotState const& bot, Plan const& plan, vec3_t& corner, Threat const*& foe)
{
    constexpr double Stride = 150., Farthest = 1100., Sight = 11000.;
    std::vector<Threat const*> lords;
    for (auto const& enemy : bot.threats)
        if (enemy.miniboss && enemy.shrinkable && enemy.health > 0 && !enemy.shrunk && !enemy.shrinking && distance(bot.pos, enemy.pos) < Sight)
        {
            if (enemy.visible) return Unreachable;
            lords.push_back(&enemy);
        }
    if (lords.empty()) return Unreachable;
    int const height = getflorzofslope(bot.sector, bot.pos.x, bot.pos.y) - bot.pos.z;
    vec3_t from = bot.pos;
    int16_t sectorNum = int16_t(bot.sector);
    double walked = 0.;
    for (int i = 0; i < plan.wayLength; ++i)
    {
        auto const& to = plan.way[i];
        double const length = distance(from, to);
        for (double done = Stride; done < length + Stride; done += Stride)
        {
            double const part = length < 1. ? 1. : std::min(1., done / length);
            vec3_t spot{ int(from.x + (double(to.x) - from.x) * part), int(from.y + (double(to.y) - from.y) * part), 0 };
            updatesector(spot.x, spot.y, &sectorNum);
            if (sectorNum < 0 || walked + length * part > Farthest) return Unreachable;
            spot.z = getflorzofslope(sectorNum, spot.x, spot.y) - height;
            for (auto const* lord : lords)
                if (visible(spot, sectorNum, lord->pos, lord->sector))
                {
                    corner = spot;
                    foe = lord;
                    return walked + length * part;
                }
        }
        walked += length;
        from = to;
    }
    return Unreachable;
}

// Would running straight towards it get the player there?
bool clearRun(DukePlayer_t const& p, vec3_t const& to)
{
    constexpr double Stride = 128.;
    vec3_t spot = p.pos;
    int16_t sectorNum = p.cursectnum;
    int const steps = int(distance(spot, to) / Stride) + 1;
    for (int step = 0; step < steps && sectorNum >= 0; ++step)
    {
        double const left = std::max(1., distance(spot, to)), length = std::min(left, Stride);
        clipmove(&spot, &sectorNum, int32_t((double(to.x) - spot.x) * length / left * 16384.),
                 int32_t((double(to.y) - spot.y) * length / left * 16384.), 164, 4 << 8, p.autostep, CLIPMASK0);
    }
    return sectorNum >= 0 && distance(spot, to) < Stride;
}

bool observeStand(Snapshot const& world, BotState& bot, int slot, bool sniped)
{
    constexpr double Sight = 9000., Reach = 5000.;
    auto& state = slotStates[slot];
    auto& duel = state.duel;
    if (!bot.footing || bot.underwater || bot.surfaceWater || bot.shrunk || bot.fuse || bot.thrown
        || int32_t(duel.standRest - world.tick) > 0
        || (!armed(bot, world.weaponIds[SHRINKER_WEAPON__STATIC])
            && !armed(bot, world.weaponIds[SHOTGUN_WEAPON__STATIC]) && !armed(bot, world.weaponIds[CHAINGUN_WEAPON__STATIC])
            && !armed(bot, world.weaponIds[PISTOL_WEAPON__STATIC]))) return false;
    std::vector<Threat const*> gunners;
    Threat const* foe = nullptr;
    for (auto const& enemy : bot.threats)
    {
        if (enemy.health <= 0 || enemy.shrunk || enemy.shrinking) continue;
        double const range = distance(bot.pos, enemy.pos);
        if (!enemy.miniboss && !enemy.commander)
        {
            if (enemy.visible && !enemy.egg && range < Sight) return false;
            continue;
        }
        if (range > Sight) continue;
        bool const asleep = enemy.miniboss && enemy.health > 1000;
        if (!asleep) gunners.push_back(&enemy);
        if (!enemy.miniboss || range > Reach || (asleep && !enemy.visible)
            || std::find(state.metLords.begin(), state.metLords.end(), enemy.id) == state.metLords.end()) continue;
        if (!foe || range < distance(bot.pos, foe->pos)) foe = &enemy;
    }
    if (!foe)
    {
        duel.stand = {};
        return false;
    }
    if (!sniped && world.tick - duel.standSearched < TickRate / 3) return false;
    duel.standSearched = world.tick;
    if (!sniped) duel.stand = {};
    if (std::find(gunners.begin(), gunners.end(), foe) == gunners.end()) gunners.push_back(foe);
    if (!findStand(world, bot, *g_player[slot].ps, gunners, *foe, duel.stand)) return false;
    // Something must come of it.
    int tally = bot.health;
    for (auto const* enemy : gunners) tally += enemy->health;
    if (!sniped || tally != duel.tally) duel.tally = tally, duel.quietSince = world.tick;
    if (world.tick - duel.quietSince > 6 * TickRate)
    {
        duel.standRest = world.tick + 15 * TickRate;
        return false;
    }
    duel.sniping = duel.active = duel.hidden = true;
    duel.foe = foe->id;
    duel.seenAt = duel.inViewAt = duel.foughtAt = world.tick;
    duel.waitingSince = 0;
    duel.look = direction(bot.pos, foe->pos);
    duel.corner = bot.pos;
    state.holdout.active = bot.holdout.active = false;
    bot.duel = duel;
    return true;
}

void observeDuel(Snapshot const& world, BotState& bot, int slot)
{
    constexpr double Sight = 16000.;
    auto& duel = slotStates[slot].duel;
    duel.active = duel.stepOut = duel.advance = duel.deeper = false;
    bool const sniped = duel.sniping;
    duel.sniping = false;
    if (observeStand(world, bot, slot, sniped)) return;
    if (bot.holdout.active && bot.holdout.distant && !bot.holdout.reached) return;
    if (!bot.footing || bot.underwater || bot.surfaceWater || bot.shrunk || bot.fuse || bot.thrown) return;
    std::vector<Threat const*> gunners;
    Threat const* nearest = nullptr;
    for (auto const& enemy : bot.threats)
    {
        if ((!enemy.miniboss && !enemy.commander) || enemy.health <= 0 || enemy.shrunk || enemy.shrinking || distance(bot.pos, enemy.pos) > Sight) continue;
        gunners.push_back(&enemy);
        if (enemy.visible && (!nearest || distance(bot.pos, enemy.pos) < distance(bot.pos, nearest->pos))) nearest = &enemy;
    }
    // A crystal ends the fight. With anything else take turns with them: hide
    // while they shoot, and shoot while they don't.
    bool const crystal = bot.weapon == world.weaponIds[SHRINKER_WEAPON__STATIC] && armed(bot, bot.weapon);
    bool const underFire = !crystal && std::any_of(gunners.begin(), gunners.end(), [](Threat const* enemy) { return enemy->visible && enemy->firing; });
    if (gunners.empty() || (int32_t(duel.restUntil - world.tick) > 0 && !underFire) || (bot.outgunned && !underFire)) return;
    // Going back and forth in front of someone who sleeps leads nowhere.
    int tally = bot.health;
    for (auto const* enemy : gunners) tally += enemy->health;
    for (int const rounds : bot.ammo) tally += rounds;
    if (tally != duel.tally || world.tick - duel.foughtAt > 3 * TickRate) duel.tally = tally, duel.quietSince = world.tick;
    duel.foughtAt = world.tick;
    if (world.tick - duel.quietSince > 12 * TickRate)
    {
        duel.quietSince = world.tick;
        duel.waitingSince = 0;
        duel.restUntil = world.tick + 20 * TickRate;
        return;
    }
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
    auto const findCover = [&](Threat const& foe, double best, bool safeOnly) {
        double closest = best;
        bool found = false, sheltered = false;
        // Don't change course as long as the last choice is still good.
        double const left = distance(bot.pos, duel.cover);
        if (left > 32. && left < best)
        {
            vec3_t spot = duel.cover;
            int16_t sectorNum = int16_t(bot.sector);
            if (walkTo(p, bot.pos, bot.sector, spot, sectorNum) && std::none_of(gunners.begin(), gunners.end(), [&](Threat const* enemy) {
                    return visible(spot, sectorNum, enemy->pos, enemy->sector) || inLineOfFire(spot, sectorNum, *enemy); })) return true;
        }
        for (int run : { 250, 450, 700, 1100, 1700, 2400 })
        {
            if (run >= best) break;
            for (int i = 0; i < Directions; ++i)
            {
                int const angle = i * 2048 / Directions;
                vec3_t spot{ bot.pos.x + mulscale14(run, sintable[(angle + 512) & 2047]), bot.pos.y + mulscale14(run, sintable[angle]), bot.pos.z };
                int16_t sectorNum = int16_t(bot.sector);
                if (!walkTo(p, bot.pos, bot.sector, spot, sectorNum) || !validSector(sectorNum)
                    || (world.rooms[sectorNum].damaging && !world.rooms[sectorNum].onDeck(spot, world.height))) continue;
                if (std::any_of(gunners.begin(), gunners.end(), [&](Threat const* enemy) {
                        return visible(spot, sectorNum, enemy->pos, enemy->sector); })) continue;
                bool const safe = std::none_of(gunners.begin(), gunners.end(), [&](Threat const* enemy) { return inLineOfFire(spot, sectorNum, *enemy); });
                if (safeOnly && !safe) continue;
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
        duel.seenAt = duel.inViewAt = world.tick;
        duel.corner = bot.pos;
        duel.look = direction(bot.pos, nearest->pos);
        duel.hidden = false;
        bool const near = distance(bot.pos, nearest->pos) < reach;
        if (near) duel.waitingSince = 0;
        // Close to the player, a battlelord starts again without a pause.
        constexpr double Restless = 2700.;
        bool const pausing = !crystal && near && !underFire && nearest->miniboss && !nearest->boss && distance(bot.pos, nearest->pos) > Restless;
        if (pausing) return;
        if (near && !underFire && !bot.reloading && !drawing(*nearest, bot.pos))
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
        // Getting the right weapon out takes longer than a run to somewhere safe.
        // Bullets hit as often there as in the open if any part of the body sticks out.
        duel.active = findCover(*nearest, !near || underFire ? 2600. : drawing(*nearest, bot.pos) ? 1800. : 900., underFire);
        if (duel.active) bot.duel = duel;
        return;
    }
    // They may have moved on. The corner is only good as long as it shows one of them.
    bool inView = false;
    if (duel.seenAt)
    {
        int16_t sectorNum = int16_t(bot.sector);
        updatesector(duel.corner.x, duel.corner.y, &sectorNum);
        inView = validSector(sectorNum) && std::any_of(gunners.begin(), gunners.end(), [&](Threat const* enemy) {
            return visible(duel.corner, sectorNum, enemy->pos, enemy->sector); });
        if (inView) duel.inViewAt = world.tick;
        else if (world.tick - duel.inViewAt > TickRate) duel.seenAt = 0;
    }
    // Strike first. A battlelord which hasn't seen the bot yet needs a moment to
    // wake up. Have the crystal or the rocket on its way by then.
    if (!duel.seenAt || world.tick - duel.seenAt > 2 * TickRate)
    {
        vec3_t corner{};
        Threat const* sleeper = nullptr;
        bool const ready = armed(bot, world.weaponIds[SHRINKER_WEAPON__STATIC]) || armed(bot, world.weaponIds[RPG_WEAPON__STATIC])
            || armed(bot, world.weaponIds[DEVISTATOR_WEAPON__STATIC]);
        if (ready && findExposure(bot, slotStates[slot].plan, corner, sleeper) < Unreachable
            && distance(corner, sleeper->pos) < reach && clearRun(p, corner))
        {
            duel.seenAt = duel.inViewAt = world.tick;
            inView = true;
            duel.corner = corner;
            duel.cover = bot.pos;
            duel.look = direction(corner, sleeper->pos);
            duel.waitingSince = duel.steppedOutAt = 0;
        }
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
    bool const waitForPause = !crystal && std::any_of(gunners.begin(), gunners.end(), [&](Threat const* enemy) {
        return enemy->firing && distance(duel.corner, enemy->pos) < Sight; });
    // Up close there is no pause to wait for. Fall back instead, as long as
    // there is somewhere to go.
    bool const restless = !crystal && !bot.cornered && first->miniboss && !first->boss && first->health > 90 && first->health <= 1000
        && int32_t(slotStates[slot].distantRest - world.tick) <= 0 && distance(duel.corner, first->pos) < 2700.;
    duel.stepOut = near && inView && !bot.reloading && !waitForPause && !restless && !drawing(*first, duel.corner);
    duel.foe = first->id;
    if (duel.stepOut) duel.steppedOutAt = world.tick;
    // Being out of sight doesn't mean being out of the way of the bullets.
    else if (std::any_of(gunners.begin(), gunners.end(), [&](Threat const* enemy) { return inLineOfFire(bot.pos, bot.sector, *enemy); }))
        duel.deeper = findCover(*first, waitForPause ? 2600. : 1200., true);
    bot.duel = duel;
}

void observeAmbush(Snapshot const& world, BotState& bot, int slot)
{
    constexpr double Nearest = 1500., Farthest = 4500., Blast = 830.;
    constexpr int Reserve = 2; // Cracked walls and tripmines need some as well.
    auto& state = slotStates[slot];
    bool const waiting = (bot.duel.active && bot.duel.hidden && !bot.duel.stepOut) || (bot.holdout.active && bot.holdout.reached);
    if (!waiting || !bot.footing || bot.shrunk || bot.thrown || bot.fuse || bot.mine.sprite >= 0 || bot.kickback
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
                if (!aliveEnemy(j) || !s.xrepeat || !enemySprite(s) || s.extra <= 0 || !validSector(s.sectnum)) continue;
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
// Up close, a small battlelord neither misses nor pauses. Without a crystal it
// takes a long line of sight to beat it. Look for one on the way which the bot
// came, so that it has to show itself far away when it follows.
int distantStand(Snapshot const& world, BotState const& bot, std::vector<std::pair<vec3_t, int16_t>> const& trail, Threat const& lord)
{
    constexpr int StepUp = 24 << 8;
    // Its bullets spread. Twice as far away only half of them hit.
    bool const longRange = armed(bot, world.weaponIds[DEVISTATOR_WEAPON__STATIC]) || armed(bot, world.weaponIds[RPG_WEAPON__STATIC]);
    // Someone who dies from the first rocket only has to be far enough for one.
    double const Wanted = !lord.miniboss ? 4500. : longRange ? 8000. : 5500.;
    double const now = distance(bot.pos, lord.pos);
    // Within this distance it never stops firing.
    constexpr double Restless = 2700.;
    double best = lord.miniboss && now < Restless ? std::max(Restless, now + 600.) : now + 1200.;
    int chosen = -1;
    for (int i = int(trail.size()) - 1; i >= 0; --i)
    {
        auto const& crumb = trail[i];
        auto const& last = i + 1 < int(trail.size()) ? trail[i + 1] : std::make_pair(bot.pos, int16_t(bot.sector));
        if (!validSector(crumb.second) || crumb.first.z < last.first.z - StepUp
            || againstBelt(crumb.second, double(crumb.first.x) - last.first.x, double(crumb.first.y) - last.first.y)
            // The bot has just walked around that corner.
            || (distance(last.first, crumb.first) > 700. && !visible(last.first, last.second, crumb.first, crumb.second))) break;
        auto const& place = sector[crumb.second];
        // A door which has shut in the meantime takes too long to open.
        if (getflorzofslope(crumb.second, crumb.first.x, crumb.first.y) - getceilzofslope(crumb.second, crumb.first.x, crumb.first.y) < PHEIGHT) break;
        if (world.rooms[crumb.second].damaging || (place.lotag >= ST_20_CEILING_DOOR && place.lotag <= ST_26_SPLITTING_ST_DOOR)) continue;
        double range = distance(crumb.first, lord.pos);
        if (range <= best) continue;
        // It isn't in sight from there. How far away will it be when it shows up?
        bool const inSight = visible(crumb.first, crumb.second, lord.pos, lord.sector);
        if (lord.stays && !inSight) continue;
        if (!inSight)
            for (int j = int(trail.size()) - 1; j > i; --j)
                if (visible(crumb.first, crumb.second, trail[j].first, trail[j].second))
                {
                    range = std::min(range, distance(crumb.first, trail[j].first));
                    break;
                }
        if (range <= best) continue;
        best = range;
        chosen = i;
        if (range >= Wanted) break;
    }
    return chosen;
}

void observeHoldout(Snapshot const& world, BotState& bot, int slot)
{
    constexpr double Spacing = 192., LongestRun = 4500., LongestShot = 2600.;
    constexpr int StepUp = 24 << 8;
    auto& state = slotStates[slot];
    auto& trail = state.trail;
    auto& hold = state.holdout;
    Threat const* lord = nullptr;
    // Without any ammunition it's better to look for some than to wait for it.
    auto const& guns = { PISTOL_WEAPON__STATIC, SHOTGUN_WEAPON__STATIC, CHAINGUN_WEAPON__STATIC, RPG_WEAPON__STATIC, DEVISTATOR_WEAPON__STATIC, FREEZE_WEAPON__STATIC };
    bool const helpless = std::none_of(guns.begin(), guns.end(), [&](int kind) { return armed(bot, world.weaponIds[kind]); });
    if (world.coop && !helpless && !armed(bot, world.weaponIds[SHRINKER_WEAPON__STATIC]))
        for (auto const& enemy : bot.threats)
        {
            if (!enemy.miniboss || enemy.health <= 0 || enemy.shrunk || enemy.shrinking || distance(bot.pos, enemy.pos) > 4500.) continue;
            // It's still there after the bot has gone around a corner.
            if (!enemy.visible && ((hold.active && hold.distant) || enemy.id != state.nearLord || world.tick - state.nearLordAt > 4 * TickRate)) continue;
            if (!lord || distance(bot.pos, enemy.pos) < distance(bot.pos, lord->pos)) lord = &enemy;
        }
    // One rocket is the end of an octabrain, which shrugs off pellets and hits hard
    // from up close. Take some steps back to where rockets can be used.
    bool const rockets = !bot.bossFight && !bot.launchBlocked && ((bot.ammo[world.weaponIds[RPG_WEAPON__STATIC]] > 3
        && armed(bot, world.weaponIds[RPG_WEAPON__STATIC]))
        || (bot.ammo[world.weaponIds[DEVISTATOR_WEAPON__STATIC]] > 10 && armed(bot, world.weaponIds[DEVISTATOR_WEAPON__STATIC])));
    if (world.coop && !lord && rockets)
        for (auto const& enemy : bot.threats)
            if (enemy.visible && enemy.health >= 150 && !enemy.shrunk && !enemy.shrinking && !enemy.drone && !enemy.egg && !enemy.boss && !enemy.miniboss
                && !(enemy.commander && armed(bot, world.weaponIds[SHRINKER_WEAPON__STATIC])) && distance(bot.pos, enemy.pos) < 2400.
                && (!lord || distance(bot.pos, enemy.pos) < distance(bot.pos, lord->pos))) lord = &enemy;
    if (lord && lord->visible && lord->miniboss)
    {
        state.nearLord = lord->id;
        state.nearLordAt = world.tick;
    }
    if (!bot.footing || bot.underwater || bot.surfaceWater || bot.shrunk)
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
    // A flash of light announces the arrival of someone. Small battlelords come
    // down from the ceiling with their guns blazing. Be gone by then.
    std::vector<std::pair<vec3_t, int16_t>> arrivals;
    for (int i = headspritestat[STAT_FX]; DUKE && i >= 0; i = nextspritestat[i])
    {
        auto const& s = sprite[i];
        if (s.picnum != RESPAWN || s.extra <= 66 - 13 || s.extra > 66 || !s.pal || !bossTile(s.hitag) || !validSector(s.sectnum)
            || distance(bot.pos, s.xyz) > 7000.) continue;
        vec3_t const landing{ s.x, s.y, getflorzofslope(s.sectnum, s.x, s.y) - PHEIGHT };
        if (!visible(bot.pos, bot.sector, s.xyz, s.sectnum) && !visible(bot.pos, bot.sector, landing, s.sectnum)) continue;
        arrivals.push_back({ s.xyz, s.sectnum });
        arrivals.push_back({ landing, s.sectnum });
    }
    // Until they have come down, they are too far overhead to take aim at.
    for (auto const& enemy : bot.threats)
    {
        if (!enemy.miniboss || !enemy.visible || enemy.dormant || enemy.shrunk || enemy.shrinking || enemy.health <= 0 || !validSector(enemy.sector)
            || (double(bot.pos.z) - enemy.pos.z) / 16. < 1.5 * distance(bot.pos, enemy.pos)) continue;
        arrivals.push_back({ enemy.pos, int16_t(enemy.sector) });
        arrivals.push_back({ { enemy.pos.x, enemy.pos.y, getflorzofslope(enemy.sector, enemy.pos.x, enemy.pos.y) - PHEIGHT }, int16_t(enemy.sector) });
    }
    menace += int(arrivals.size());
    bot.arriving = !arrivals.empty();
    for (auto const& enemy : bot.threats)
        if (enemy.visible && !enemy.protectedTarget && !enemy.shrunk && !enemy.shrinking && !enemy.drone && !enemy.egg && enemy.health > 0 && distance(bot.pos, enemy.pos) < 7000.)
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
        auto const start = std::find_if(trail.begin(), trail.end(), [&](std::pair<vec3_t, int16_t> const& crumb) { return distance(crumb.first, hold.pos) < 1.; });
        // Following every step of the way back takes too long under fire. Cut
        // the corners, but stick to the way which the bot has come among mines.
        if (!hold.reached && std::none_of(world.mines.begin(), world.mines.end(), [&](Tripwire const& mine) {
                return wireDistance(mine, bot.pos.x, bot.pos.y) < 2000.; }))
            for (auto crumb = start; crumb != trail.end(); ++crumb)
            {
                vec3_t spot = crumb->first;
                int16_t sectorNum = -1;
                if (!walkTo(*g_player[slot].ps, bot.pos, bot.sector, spot, sectorNum) || std::abs(int64_t(spot.z) - crumb->first.z) > (16 << 8)) continue;
                hold.next = crumb->first;
                trail.erase(crumb + 1, trail.end());
                break;
            }
        // Remember where it goes meanwhile.
        if (!trail.empty() && distance(trail.back().first, bot.pos) >= 2. * Spacing) trail.push_back({ bot.pos, int16_t(bot.sector) });
        if (!hold.reached && distance(bot.pos, hold.pos) < 160.)
        {
            hold.reached = true;
            state.holdReachedAt = world.tick;
        }
        // It has followed. Get away from it once more.
        if (lord && (hold.reached || !hold.distant)) hold.active = false;
        // Nor is it a good place if someone shoots from where the bot can't shoot back,
        // or is about to, like a battlelord right overhead.
        bool const watched = bot.underFire || std::any_of(bot.threats.begin(), bot.threats.end(), [&](Threat const& enemy) {
            return (enemy.miniboss || enemy.commander) && enemy.visible && !enemy.dormant && enemy.health > 0 && !enemy.shrunk && !enemy.shrinking; });
        bool const exposed = hold.reached && watched && state.plan.targetId < 0 && world.tick - state.holdReachedAt > TickRate / 2;
        bool const blocked = exposed || (!hold.reached && state.stuck > 10);
        // Most of those who follow show up within two seconds.
        bool const frail = bot.health + bot.inventory[GET_SHIELD] / 2 < 45;
        bool const waited = hold.reached && world.tick - state.holdSeen > (hold.distant || frail ? 4 * TickRate : 9 * TickRate / 4)
            && world.tick - state.holdReachedAt > TickRate;
        bool const late = world.tick - state.holdStarted > (hold.reached ? 40 : 6) * TickRate;
        if (hold.active && (waited || late || blocked || (!hold.distant && !hasBullets(world, bot))))
        {
            hold.active = false;
            // Someone who doesn't follow has to be fought where they stand.
            if (hold.reached && int32_t(state.holdSeen - state.holdReachedAt) <= 0) ++state.holdAttempts;
            bool const futile = late || blocked || ++state.holdAttempts >= (hold.distant ? 6 : 3);
            (hold.distant ? state.distantRest : state.holdRest) = world.tick + (futile ? hold.distant ? 8 : 25 : 1) * TickRate;
            if (futile)
            {
                state.holdAttempts = 0;
                state.holdFailed = hold.pos;
            }
        }
        bot.holdout = hold;
        if (hold.active || !lord) return;
    }
    if (trail.empty() || distance(trail.back().first, bot.pos) >= Spacing) trail.push_back({ bot.pos, int16_t(bot.sector) });
    if (trail.size() > 64) trail.erase(trail.begin());
    if (lord && int32_t(state.distantRest - world.tick) <= 0)
    {
        int const stand = distantStand(world, bot, trail, *lord);
        if (stand >= 0)
        {
            hold = { trail[stand].first, bot.pos, trail.back().first, true, false, true };
            state.holdStarted = state.holdSeen = world.tick;
            bot.holdout = hold;
            return;
        }
        bot.cornered = lord->miniboss;
    }
    bool const weak = bot.health + bot.inventory[GET_SHIELD] / 2 < 45;
    // Those in another part of the level may well come after the bot.
    bool const resting = int32_t(state.holdRest - world.tick) > 0 && distance(bot.pos, state.holdFailed) < 6000.;
    if (menace < (weak ? 1 : 2) || (resting && arrivals.empty()) || !hasBullets(world, bot)) return;

    vec3_t previous = bot.pos, opening = bot.pos;
    int16_t previousSector = bot.sector, openingSector = bot.sector;
    int spot = -1;
    double walked = 0., nearestSide = Unreachable;
    struct { vec3_t pos{}; int16_t sector = -1; int crumb = -1; } side;
    for (int i = int(trail.size()) - 1; i >= 0; --i)
    {
        auto const& crumb = trail[i];
        // Several steps or a ramp can lie between two of them.
        auto const climbable = [&] {
            if (distance(previous, crumb.first) < 1.25 * Spacing) return false;
            vec3_t to = crumb.first;
            int16_t sectorNum = -1;
            return walkTo(*g_player[slot].ps, previous, previousSector, to, sectorNum) && std::abs(int64_t(to.z) - crumb.first.z) < (48 << 8); // It may have been in the air there.
        };
        if (!validSector(crumb.second) || (crumb.first.z < previous.z - StepUp && !climbable())
            || againstBelt(crumb.second, double(crumb.first.x) - previous.x, double(crumb.first.y) - previous.y)
            || !visible(previous, previousSector, crumb.first, crumb.second)) break;
        walked += distance(previous, crumb.first);
        previous = crumb.first;
        previousSector = crumb.second;
        auto const inSight = [&](vec3_t const& pos, int16_t sectorNum) {
            return std::any_of(bot.threats.begin(), bot.threats.end(), [&](Threat const& enemy) {
                return enemy.health > 0 && !enemy.shrunk && !enemy.egg && distance(enemy.pos, pos) < 9000.
                    && visible(pos, sectorNum, enemy.pos, enemy.sector);
            }) || std::any_of(arrivals.begin(), arrivals.end(), [&](auto const& from) { return visible(pos, sectorNum, from.first, from.second); });
        };
        bool const exposed = inSight(crumb.first, crumb.second);
        // The way here can lie in their line of fire all along. Look around the corners next to it.
        if (exposed && !arrivals.empty() && walked < nearestSide)
            for (int range : { 400, 800, 1200 })
                for (int angle = 0; angle < 2048 && walked + range < nearestSide; angle += 128)
                {
                    vec3_t to = crumb.first;
                    to.x += mulscale14(range, sintable[(angle + 512) & 2047]);
                    to.y += mulscale14(range, sintable[angle]);
                    int16_t sectorNum = -1;
                    if (!walkTo(*g_player[slot].ps, crumb.first, crumb.second, to, sectorNum) || !validSector(sectorNum) || inSight(to, sectorNum)) continue;
                    nearestSide = walked + range;
                    side.pos = to, side.sector = sectorNum, side.crumb = i;
                }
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
    if (side.crumb >= 0 && (spot < 0 || nearestSide < walked))
    {
        opening = trail[side.crumb].first;
        spot = side.crumb;
        trail.insert(trail.begin() + spot, { side.pos, side.sector });
    }
    if (spot < 0) return;
    hold = { trail[spot].first, opening, trail.back().first, true, false, false };
    state.holdStarted = state.holdSeen = world.tick;
    bot.holdout = hold;
}

// Where does a straight walk to a spot end? Never step over a ledge.
bool walkTo(DukePlayer_t const& p, vec3_t const& from, int fromSector, vec3_t& spot, int16_t& sectorNum, bool wade)
{
    vec3_t pos = from;
    sectorNum = int16_t(fromSector);
    auto& body = sprite[p.i];
    auto const cstat = body.cstat;
    body.cstat = 0;
    int const steps = std::max(1, int(distance(from, spot) / 300.));
    // A bridge of sprites can span a pit.
    auto const ground = [&](int sect) {
        int const floor = getflorzofslope(sect, pos.x, pos.y);
        return floor - pos.z > PHEIGHT + p.autostep ? footing(p, pos, sect, 64) : floor;
    };
    bool fits = true;
    for (int i = 0; i < steps && fits; ++i)
    {
        int floor = ground(sectorNum);
        // The feet can rest on the edge of something next to the player.
        if (!i && p.on_ground && from.x == p.pos.x && from.y == p.pos.y && floor - from.z > PHEIGHT + p.autostep) floor = from.z + PHEIGHT;
        vec3_t const before = pos;
        int const dx = (spot.x - from.x) / steps, dy = (spot.y - from.y) / steps;
        fits = !againstBelt(sectorNum, dx, dy);
        if (!fits) break;
        clipmove(&pos, &sectorNum, dx * 16384, dy * 16384, 164, 4 << 8, p.autostep, CLIPMASK0);
        fits = validSector(sectorNum) && std::abs(pos.x - before.x - dx) < 32 && std::abs(pos.y - before.y - dy) < 32;
        if (!fits) break;
        int const drop = ground(sectorNum) - floor;
        fits = std::abs(drop) <= p.autostep && (wade || sector[sectorNum].lotag != ST_1_ABOVE_WATER) && sector[sectorNum].lotag != ST_2_UNDERWATER;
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
        hitdata_t hit{};
        hitscan(&pos, sectorNum, aim.x - pos.x, aim.y - pos.y, aim.z - pos.z, &hit, CLIPMASK1);
        if (sprite[target].cstat & CSTAT_SPRITE_BLOCK_HITSCAN) return hit.sprite == target;
        // The blast has to go off next to it.
        if (distance({ hit.x, hit.y, hit.z }, aim) > 512.) return false;
        if (bot.ammo[world.weaponIds[HANDBOMB_WEAPON__STATIC]] > 0) return true;
        // A rocket also needs some room around it until it is far enough away.
        constexpr int Margin = 96, Headroom = 6 << 8;
        int const look = direction(pos, aim);
        double const safeRange = world.splashRadius + 450.;
        for (auto const& offset : { std::pair<int, int>{ -Margin, 0 }, { Margin, 0 }, { 0, -Headroom }, { 0, Headroom } })
        {
            vec3_t from = pos;
            from.x += mulscale14(offset.first, sintable[(look + 1024) & 2047]);
            from.y += mulscale14(offset.first, sintable[(look + 512) & 2047]);
            from.z += offset.second;
            int16_t sector = int16_t(sectorNum);
            updatesector(from.x, from.y, &sector);
            if (sector < 0) return false;
            hitscan(&from, sector, aim.x - pos.x, aim.y - pos.y, aim.z - pos.z, &hit, CLIPMASK1);
            if (hit.sect >= 0 && distance(pos, { hit.x, hit.y, hit.z }) <= safeRange) return false;
        }
        return true;
    };
    auto const crossesWire = [&](vec3_t const& to) {
        for (int i = 1; i <= 8; ++i)
            for (auto const& mine : world.mines)
                if (wireInTheWay(world, bot.pos, mine)
                    && wireDistance(mine, bot.pos.x + (to.x - bot.pos.x) * i / 8., bot.pos.y + (to.y - bot.pos.y) * i / 8.) < 260.) return true;
        return false;
    };
    // Bullets go right through some of them. Only a blast sets those off, and
    // that must not reach back.
    auto const inRange = [&](vec3_t const& pos) {
        if (sprite[target].cstat & CSTAT_SPRITE_BLOCK_HITSCAN) return true;
        double const range = distance(pos, spriteCenter(target));
        if (bot.ammo[world.weaponIds[HANDBOMB_WEAPON__STATIC]] > 0) return range > 1000. && range < 6000.;
        for (int weapon : { RPG_WEAPON__STATIC, DEVISTATOR_WEAPON__STATIC })
            if (armed(bot, world.weaponIds[weapon]) && range > mineLaunchRange(weapon, world.splashRadius) + 50.) return true;
        return false;
    };
    struct Spot { vec3_t pos; int16_t sector; bool safe, sees; };
    std::vector<Spot> spots;
    auto const add = [&](vec3_t const& pos, int16_t sectorNum) {
        spots.push_back({ pos, sectorNum, harm(pos, sectorNum) == 0., inRange(pos) && inSight(pos, sectorNum) });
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

// The shells of a battlelord stay where they come to rest, and go off as soon as
// someone comes near them or something hits them.
bool restingShell(int i)
{
    return DUKE && E_SpriteIsValid(i) && sprite[i].picnum == MORTER && sprite[i].xrepeat && sprite[i].yrepeat && !sprite[i].xvel
        && !actor[i].t_data[3] && validSector(sprite[i].sectnum);
}

void observeBarricade(Snapshot const& world, BotState& bot, int slot)
{
    constexpr int Patience = 3 * TickRate, Limit = 25 * TickRate;
    auto& state = slotStates[slot];
    auto& job = state.barricade;
    auto const& p = *g_player[slot].ps;
    if (job.sprite >= 0)
    {
        bool const there = explosiveProp(job.sprite) || restingShell(job.sprite);
        if (!there || world.tick - job.since > Limit)
        {
            auto const entry = std::find_if(state.propTime.begin(), state.propTime.end(), [&](auto const& e) { return e.first == job.sprite; });
            if (entry != state.propTime.end()) entry->second = there ? -60 * TickRate : 0;
            job = {};
            return;
        }
    }
    else
    {
        int const portal = state.plan.portal;
        if (!hasBullets(world, bot)) return;
        // There is no way around this shell.
        for (auto const& entry : state.propTime)
            if (entry.second >= int(TickRate) && restingShell(entry.first) && distance(sprite[entry.first].xyz, bot.pos) < 4000.) job.sprite = entry.first, job.since = world.tick;
        if (job.sprite < 0 && (portal < 0 || portal >= numwalls)) return;
        if (job.sprite < 0)
        {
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
        }
        if (job.sprite < 0) return;
    }
    // Go back along the way here until all of them are out of reach.
    double const reach = g_seenineRadius + 250.;
    std::vector<vec3_t> props;
    for (int status : { STAT_ACTOR, STAT_ZOMBIEACTOR, STAT_STANDABLE, STAT_DEFAULT })
        for (int i = headspritestat[status]; i >= 0; i = nextspritestat[i])
            if ((explosiveProp(i) || restingShell(i)) && distance(sprite[i].xyz, sprite[job.sprite].xyz) < 2. * reach) props.push_back(sprite[i].xyz);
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
        return hit.sprite >= 0 && (explosiveProp(hit.sprite) || restingShell(hit.sprite));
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
    // Things may look different after a while, or from the other side.
    for (auto& entry : spent)
        if (entry.second > Patience && (entry.second -= PlanningInterval) <= Patience) entry.second = 0;
    if (job.target >= 0)
    {
        bool const lost = distance(bot.pos, job.pos) > Range + 1000. || distance(bot.pos, job.stand) > 3000.;
        bool started = !live(job.target);
        for (int i = headspritestat[STAT_STANDABLE]; i >= 0; i = nextspritestat[i])
            started |= live(i) && actor[i].t_data[2] > 0 && distance(sprite[i].xyz, job.pos) < g_tripbombRadius;
        if (!job.hit && started) job.hit = world.tick;
        // Something between it and the blasts protects it from the next one, too.
        if (bot.unsupported && !job.hit && !(sprite[job.target].cstat & CSTAT_SPRITE_BLOCK_HITSCAN))
        {
            constexpr int Shots = 2;
            int stock = 0;
            for (int weapon : { HANDBOMB_WEAPON, RPG_WEAPON, DEVISTATOR_WEAPON }) stock += bot.ammo[weapon];
            if (job.stock > stock) job.shots += job.stock - stock, job.firedAt = world.tick;
            job.stock = stock;
            if (!bot.thrown && job.shots >= Shots && world.tick - job.firedAt > TickRate / 2) wait(job.target) = Patience + 600 * TickRate;
            else if (!bot.inFlight && !spareExplosives(world, bot)) wait(job.target) = Patience + 30 * TickRate;
        }
        // Stay in the shelter until the last one has gone off.
        if (lost || (job.hit ? world.tick - job.hit > 2 * TickRate : wait(job.target) > Patience)) job = {};
        else
        {
            auto& waited = wait(job.target);
            if (!job.hit && !world.rooms[bot.sector].moving && (waited += PlanningInterval) > Patience)
            {
                waited = Patience + 60 * TickRate;
                // The ones next to it won't be any easier.
                for (int i = headspritestat[STAT_STANDABLE]; bot.unsupported && i >= 0; i = nextspritestat[i])
                    if (i != job.target && live(i) && distance(sprite[i].xyz, job.pos) < 3000.) wait(i) = Patience + 120 * TickRate;
            }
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
            if (wait(i) > Patience || !(sprite[i].cstat & CSTAT_SPRITE_BLOCK_HITSCAN ? hasBullets(world, bot) : spareExplosives(world, bot))) continue;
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

// The engine holds up a player with a square, which reaches farther across a
// slanted edge than along the axes.
bool holdsUp(uwallptr_t a, uwallptr_t b, vec3_t const& pos)
{
    constexpr double Reach = 172.;
    double from = 0., to = 1.;
    auto const clip = [&](double start, double delta) {
        if (std::abs(delta) < 1.) return std::abs(start) < Reach;
        double const one = (-Reach - start) / delta, two = (Reach - start) / delta;
        from = std::max(from, std::min(one, two));
        to = std::min(to, std::max(one, two));
        return from < to;
    };
    return clip(double(a->x) - pos.x, double(b->x) - a->x) && clip(double(a->y) - pos.y, double(b->y) - a->y);
}

// Leaning over an edge, a player still stands on the floor next door.
int ledgeUnderfoot(DukePlayer_t const& p)
{
    auto const& pit = sector[p.cursectnum];
    int const feet = p.pos.z + PHEIGHT;
    if (!p.on_ground || p.spritebridge || p.jetpack_on || p.jumping_counter
        || int64_t(getflorzofslope(p.cursectnum, p.pos.x, p.pos.y)) - feet <= (24 << 8)) return p.cursectnum;
    int best = p.cursectnum;
    double nearest = INT32_MAX;
    for (int w = pit.wallptr, end = w + pit.wallnum; w < end; ++w)
    {
        if (!validSector(wall[w].nextsector) || !holdsUp((uwallptr_t)&wall[w], (uwallptr_t)&wall[wall[w].point2], p.pos)) continue;
        auto const& a = wall[w];
        auto const& b = wall[a.point2];
        double const range = segmentDistance({ a.x, a.y, 0 }, { b.x, b.y, 0 }, p.pos.x, p.pos.y);
        if (range < nearest && std::abs(int64_t(getflorzofslope(a.nextsector, p.pos.x, p.pos.y)) - feet) <= (8 << 8))
            nearest = range, best = a.nextsector;
    }
    return best;
}

// A hop in place doesn't lead away from the ledge.
int standingRoom(SlotState& state, DukePlayer_t const& p)
{
    int const room = ledgeUnderfoot(p);
    if (room != p.cursectnum)
    {
        state.ledge = room;
        state.ledgePit = p.cursectnum;
        return room;
    }
    if (p.jetpack_on || p.cursectnum != state.ledgePit || !validSector(state.ledge) || (p.on_ground && !p.jumping_counter))
    {
        state.ledge = state.ledgePit = -1;
        return room;
    }
    auto const& pit = sector[p.cursectnum];
    if (int64_t(p.pos.z) + PHEIGHT > int64_t(getflorzofslope(state.ledge, p.pos.x, p.pos.y)) + (8 << 8)) return room;
    for (int w = pit.wallptr, end = w + pit.wallnum; w < end; ++w)
        if (wall[w].nextsector == state.ledge && holdsUp((uwallptr_t)&wall[w], (uwallptr_t)&wall[wall[w].point2], p.pos)) return state.ledge;
    return room;
}

// Does the straight line to a point outside this room leave it right into the
// other room?
bool leadsBack(int sectorNum, int other, vec3_t const& from, vec3_t const& to)
{
    double const dx = double(to.x) - from.x, dy = double(to.y) - from.y;
    double nearest = 1.;
    int next = -1;
    for (int w = sector[sectorNum].wallptr, end = w + sector[sectorNum].wallnum; w < end; ++w)
    {
        auto const& a = wall[w];
        auto const& b = wall[a.point2];
        double const x = double(a.x) - from.x, y = double(a.y) - from.y, u = double(b.x) - a.x, v = double(b.y) - a.y;
        double const cross = dx * y - dy * x, d = dx * v - dy * u, t = x * v - y * u;
        if (cross * (cross + d) > 0. || t * (t - d) >= 0. || t / d >= nearest) continue;
        nearest = t / d;
        next = a.cstat & 1 ? -1 : a.nextsector;
    }
    return next == other;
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
    bot.sector = !validSector(p.cursectnum) ? -1 : DUKE && rules::coop() ? standingRoom(slotStates[slot], p) : p.cursectnum;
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
    if (world.duke && world.coop && bot.thrown) findShelter(world, bot, p, slot);
    bot.accessMask = p.got_access;
    // The pickup scripts check width, while movement and firing check height.
    bot.shrunk = world.duke ? (sprite[p.i].xrepeat < 32 || sprite[p.i].yrepeat < 32) : sprite[p.i].xrepeat < 8;
    if (world.duke && bot.shrunk && (slotStates[slot].alone || sector[bot.sector].floorz - sector[bot.sector].ceilingz >= PHEIGHT)) bot.shrunkFor = shrunkFor(p);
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
    bot.exitIn = world.duke && bot.exiting && !p.fist_incs ? p.timebeforeexit : 0;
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
    bot.alighting = bot.lastTrain >= 0 && world.tick - state.trainTick < 8 * TickRate;
    auto const& turn = state.plan.turn;
    if (turn.sector == bot.sector && int32_t(turn.until - world.tick) > 0) bot.turningTo = state.plan.portal;
    // Finish opening a door, but don't try forever.
    if (state.plan.innerDoor < 0) slotStates[slot].innerDoorAt = world.tick;
    if (world.coop && state.plan.innerDoor >= 0 && world.tick - state.innerDoorAt < 6 * TickRate) bot.innerDoor = state.plan.innerDoor;
    if (bot.sector != turn.sector && validSector(turn.sector)
        && int32_t(turn.until - world.tick) > 0
        && p.on_ground && world.coop && (sector[bot.sector].floorz == sector[turn.sector].floorz
            || (!(world.mask & ~BIT(slot)) && std::abs(getflorzofslope(bot.sector, bot.pos.x, bot.pos.y)
                - getflorzofslope(turn.sector, bot.pos.x, bot.pos.y)) <= p.autostep))
        && (turn.rounded || distance(bot.pos, turn.first) < 2 * ProbeDistance
            || (!(world.mask & ~BIT(slot)) && leadsBack(bot.sector, turn.sector, bot.pos, turn.first)))
        && distance(bot.pos, turn.second) > 84.)
        bot.turn = turn;
    bot.usedControls = state.usedControls;
    bot.controlUses = state.controlUses;
    bot.headingFor = state.plan.headingFor;
    bot.doorstep = state.plan.doorstep;
    bot.warped = p.transporter_hold > 0 && world.rooms[bot.sector].warpPad;
    bot.boarding = -1;
    for (auto const& edge : world.rooms[bot.sector].portals)
        if (edge.id == state.plan.portal) bot.boarding = edge.destination;
    bot.fleeing = state.plan.fleeing;
    bot.bossRefuge = state.plan.refuge;
    // The plan has nothing but the landing in it during a jump. Don't forget what it was for.
    if (state.plan.jumpTo < 0) slotStates[slot].fetching = state.plan.pickupSprite;
    bot.fetching = slotStates[slot].fetching;
    bot.retreating = state.plan.retreating;
    bot.spring = state.plan.spring;
    for (auto const& well : state.dryWells)
        if (int32_t(well.second - world.tick) > 0) bot.dryWells.push_back(well.first);
    bot.leaving = state.plan.leaving;
    bot.thirsty = slotStates[slot].thirsty = (state.thirsty || state.plan.drinking) && bot.health > 0 && bot.health < bot.maxHealth;
    bot.lastObjective = state.plan.objective;
    if (state.plan.hunting != state.hunting) slotStates[slot].hunting = state.plan.hunting, slotStates[slot].huntingSince = world.tick;
    else if (state.hunting >= 0 && world.tick - state.huntingSince > 20 * TickRate) slotStates[slot].spared.push_back(state.hunting), slotStates[slot].hunting = -1;
    bot.spared = slotStates[slot].spared;
    bot.discovered = state.discovered;
    bot.lostWay = world.tick - state.knewWayAt;
    bot.age = world.tick - state.revivedAt;
    bot.restocking = state.restocked ? world.tick - state.restockedFrom : 0;
    bot.mending = int32_t(state.mendingUntil - world.tick) > 0;
    bot.known = state.known;
    bot.furthest = state.furthest;
    bot.gainedAt = state.gainedAt;
    bot.crossing = state.plan.crossing;
    bot.crossingUntil = state.plan.crossingUntil;
    // Having decided to call a lift again, give it the time to get to the switch.
    if (world.tick - state.lastObjectiveAt > 4 * TickRate) slotStates[slot].idleUntil = world.tick + 20 * TickRate;
    bot.idle = int32_t(state.idleUntil - world.tick) > 0;
    bot.outOfIdeas = world.tick - state.lastObjectiveAt > 60 * TickRate;
    // Rather risk a life than wait forever on a ledge which is too high.
    if (bot.outOfIdeas) slotStates[slot].desperateUntil = world.tick + 20 * TickRate;
    bot.resigned = world.coop && !(world.mask & ~BIT(slot)) && world.tick - state.newsAt > 150 * TickRate;
    bot.desperate = world.duke && world.coop && (bot.resigned || int32_t(state.desperateUntil - world.tick) > 0);
    bot.cautious = state.cautious;
    bot.firstLife = state.firstLife;
    bot.engagedTarget = state.plan.targetId;
    if (world.duke && world.coop)
    {
        auto& own = slotStates[slot];
        if (own.plan.defensiveFire && own.plan.weapon >= 0 && own.plan.weapon != own.drawn)
        {
            own.drawn = own.plan.weapon;
            own.drawnAt = world.tick;
        }
        if (p.curr_weapon == own.drawn && p.kickback_pic > 0) own.drawnAt = 0;
        bot.drawn = own.drawnAt && world.tick - own.drawnAt < 45 ? own.drawn : -1;
    }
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
    // Each step of a staircase leaves the player in the air for a moment, and so
    // does each hop over slime. That's no reason to forget about a fight.
    bot.footing = bot.grounded || (!p.jetpack_on && p.truefz - p.pos.z <= PHEIGHT + 2 * JumpRise
        && (!p.jumping_counter || currentTick - slotStates[slot].hoppedAt < TickRate));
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
    else if (world.duke && world.coop && state.plan.jumpTo >= 0 && !p.on_ground && !p.jetpack_on && world.tick - state.plan.tick <= PlanLifetime)
    {
        // Above the landing, but not down yet. Leave the rest to landOn().
        bot.jumpTo = state.plan.jumpTo;
        bot.jumpSpeed = state.plan.speed;
        bot.landing = state.plan.approach;
    }
    if (state.plan.pool == bot.sector && world.rooms[bot.sector].flatSlime && !world.rooms[bot.sector].moving
        && world.tick - state.enteredAt < 2 * TickRate && world.tick - state.plan.tick <= PlanLifetime)
        bot.shore = state.plan.shore;
    if (world.duke && world.coop && bot.jetpack && !(world.mask & ~BIT(slot)) && !world.rooms[bot.sector].deepPit)
    {
        if (world.rooms[bot.sector].concave) observeBends(bot, bot.sector, bot.pos.z, bot.step, false, true, true);
    }
    else if (world.coop && !bot.underwater && (!bot.jetpack || world.rooms[bot.sector].deepPit))
    {
        bool const alone = !(world.mask & ~BIT(slot));
        Layout props;
        if (alone && world.duke) addProps(props, bot.sector, bot.pos, bot.step);
        if (world.rooms[bot.sector].concave || !props.outline.empty())
            observeBends(bot, bot.sector, bot.pos.z, bot.step, state.immediateReturns >= 4, alone);
        if (alone && world.duke) addOpeningLeaves(bot, bot.sector, bot.pos);
        if (alone && world.duke && !bot.bends.empty()) observeBeyond(bot, bot.step);
        bot.outline.insert(bot.outline.end(), props.outline.begin(), props.outline.end());
        bot.bends.insert(bot.bends.end(), props.bends.begin(), props.bends.end());
    }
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
        if (int32_t(world.tick - blocked.until) < 0 && (!blocked.shape || blocked.shape == openingShape(blocked.id))) bot.avoidPortals[i] = blocked.id;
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
    if (std::min(world.tick - state.lastObjectiveAt, world.tick - state.busyAt) > 20 * TickRate) slotStates[slot].aimlessUntil = world.tick + 20 * TickRate;
    bot.aimless = bot.unsupported && int32_t(state.aimlessUntil - world.tick) > 0;
    if (bot.fetching >= 0) slotStates[slot].wanted = bot.fetching, slotStates[slot].wantedAt = world.tick;
    if (world.tick - state.wantedAt < 2 * TickRate) bot.wanted = state.wanted;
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
        bot.threats.back().drift = velocity(other);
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
                if (!aliveEnemy(i) || !s.xrepeat || !s.yrepeat || (world.coop && !prey && (s.cstat & 33024) != 256) || !enemySprite(s) || !validSector(s.sectnum)) continue;
                auto const aim = spriteCenter(i);
                if (distance(bot.pos, aim) > (bot.unsupported && bossTile(s.picnum) ? 25000. : 16000.)) continue;
                bool seen = visible(bot.pos, bot.sector, aim, s.sectnum);
                if (!seen && bot.unsupported && smallLord(i))
                {
                    // It is wide enough to fight without its middle in sight.
                    vec3_t part{};
                    Threat lord{};
                    lord.pos = aim, lord.id = i, lord.sector = s.sectnum;
                    seen = exposedEdge(bot.pos, bot.sector, lord, part) >= 80.;
                }
                // Windows on a passing car are transparent but can block bullets.
                if (seen && world.rooms[s.sectnum].train >= 0 && bot.sector != s.sectnum)
                {
                    hitdata_t hit{};
                    hitscan(&bot.pos, bot.sector, aim.x - bot.pos.x, aim.y - bot.pos.y, aim.z - bot.pos.z, &hit, CLIPMASK1);
                    seen = hit.sprite == i;
                }
                seen &= !world.coop || i != state.standoff.futile;
                // Every shot at someone who can't be hurt yet is wasted. Only
                // get ready for those who are about to wake up close by.
                bool const dormant = seen && bot.unsupported && untouchable(i) && distance(bot.pos, aim) > 4500.;
                seen &= !dormant;
                // A boss can rise into the arena on a lift. Keep clear of the pit
                // while it comes up, but wait for an actual line of fire to shoot.
                bool const boss = !s.pal && bossTile(s.picnum)
                    && (seen || visible(bot.pos, bot.sector, { aim.x, aim.y, bot.pos.z }, s.sectnum));
                bot.threats.push_back({ aim, velocity(s), i, s.sectnum, std::max<int>(1, s.extra), seen, false, attackUntil(i, false), false, boss, s.picnum == EGG,
                                        s.pal && (bossTile(s.picnum) || s.picnum == BOSS1STAYPUT), DUKE && s.picnum == DRONE,
                                        shrinkableEnemy(s) && s.xrepeat >= SmallestShrinkable, DUKE && (s.picnum == COMMANDER || s.picnum == COMMANDERSTAYPUT), shrunkEnemy(s),
                                        shrinkingEnemy(i), DUKE && i == state.rayTarget && rayUnderway(p, i),
                                        DUKE && (s.picnum == LIZMAN || s.picnum == LIZMANSTAYPUT || s.picnum == LIZMANSPITTING || s.picnum == LIZMANJUMP),
                                        DUKE && (s.picnum == PIGCOP || s.picnum == PIGCOPSTAYPUT || s.picnum == PIGCOPDIVE),
                                        DUKE && s.picnum >= GREENSLIME && s.picnum < GREENSLIME + 8, raisedGun(i) });
                bot.threats.back().drift = drift(i);
                bot.threats.back().stays = DUKE && s.picnum == BOSS1STAYPUT;
                bot.threats.back().dormant = dormant;
                bot.threats.back().asleep = s.statnum == STAT_ZOMBIEACTOR;
                auto& met = slotStates[slot].metLords;
                if (seen && bot.threats.back().miniboss && std::find(met.begin(), met.end(), i) == met.end()) met.push_back(i);
                if (!bot.bossNearby && boss && seen && bot.unsupported && underFire)
                    observeCover(bot, aim, s.sectnum);
                bot.bossNearby |= boss;
            }
        }
    }
    for (int const lord : slotStates[slot].metLords)
        if (aliveEnemy(lord) && sprite[lord].pal && bossTile(sprite[lord].picnum) && !shrunkEnemy(sprite[lord]) && !spentLord(sprite[lord])) bot.lords.push_back(sprite[lord].xyz);
    bot.poor = world.duke && world.coop && bot.unsupported && usableAmmo(bot, world.weaponIds[SHRINKER_WEAPON__STATIC]) < 3
        && firepower(world, bot) - 5. * usableAmmo(bot, world.weaponIds[PISTOL_WEAPON__STATIC]) < 1000.;
    // The rest of the ammunition won't do against a battlelord. There are better
    // guns to be had elsewhere, so go and get one of them instead.
    double toughest = 0.;
    for (auto const& enemy : bot.threats)
        if (enemy.miniboss && !enemy.boss && enemy.health > 0 && !enemy.shrunk && !enemy.shrinking) toughest = std::max(toughest, double(enemy.health));
    bot.outgunned = world.duke && world.coop && bot.unsupported && toughest > 0. && firepower(world, bot) < .6 * toughest
        && !armed(bot, world.weaponIds[SHRINKER_WEAPON__STATIC]) && !armed(bot, world.weaponIds[HANDBOMB_WEAPON__STATIC])
        && std::any_of(world.pickups.begin(), world.pickups.end(), [&](Pickup const& item) {
            return item.available && item.kind == PickupKind::Weapon && item.kindIndex != TRIPBOMB_WEAPON__STATIC && item.kindIndex != PISTOL_WEAPON__STATIC
                && bot.discovered.size() == world.rooms.size() && bot.discovered[item.sector] && !avoidingPickup(bot, item.sprite) && pickupValue(world, bot, item, false) > 0.f; });
    slotStates[slot].outgunned = bot.outgunned;
    slotStates[slot].alone = bot.unsupported;
    bot.launchBlocked = int32_t(slotStates[slot].noLaunchUntil - world.tick) > 0;
    bot.boltBlocked = int32_t(slotStates[slot].noBoltUntil - world.tick) > 0 ? slotStates[slot].noBoltTarget : -1;
    // From elsewhere there may be nothing in the way.
    bot.rayFutile = int32_t(slotStates[slot].blockedRay.until - world.tick) > 0 && distance(slotStates[slot].blockedRay.from, bot.pos) < 1200.
        ? slotStates[slot].blockedRay.target : -1;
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
        // Don't wake up a battlelord while fighting someone else.
        if (world.coop && !bot.bossFight)
            for (auto const& lord : bot.threats)
            {
                if (!lord.miniboss || lord.id == target || lord.visible || lord.dormant || lord.health <= 0 || lord.shrunk || lord.shrinking || distance(bot.pos, lord.pos) > 11000.) continue;
                for (int i = 0; i < Directions; ++i)
                {
                    auto& probe = bot.probes[i];
                    int const angle = i * 2048 / Directions;
                    vec3_t spot{ bot.pos.x + mulscale14(800, sintable[(angle + 512) & 2047]), bot.pos.y + mulscale14(800, sintable[angle]), bot.pos.z };
                    int16_t sectorNum = int16_t(bot.sector);
                    probe.losesTarget |= (validSector(probe.sector) && visible(probe.pos, probe.sector, lord.pos, lord.sector))
                        || (walkTo(p, bot.pos, bot.sector, spot, sectorNum) && visible(spot, sectorNum, lord.pos, lord.sector));
                }
            }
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
        // The same with someone who can't be hurt from here, despite all the shooting.
        auto& vain = slotStates[slot].vain;
        for (auto& enemy : bot.threats)
        {
            auto entry = std::find_if(vain.begin(), vain.end(), [&](auto const& e) { return e.id == enemy.id; });
            if (enemy.id == target && enemy.visible && !enemy.miniboss && !enemy.boss)
            {
                if (entry == vain.end()) entry = vain.insert(vain.end(), { enemy.id, enemy.health, 0, world.tick, world.tick });
                if (enemy.health != entry->health || enemy.shrunk || enemy.shrinking || world.tick - entry->seenAt > 30 * TickRate) entry->ticks = 0;
                else entry->ticks += std::min<uint32_t>(world.tick - entry->seenAt, TickRate / 4);
                entry->health = enemy.health;
                entry->seenAt = world.tick;
                if (entry->ticks > 15 * TickRate)
                {
                    entry->ticks = 0;
                    entry->until = world.tick + 30 * TickRate;
                }
            }
            if (entry != vain.end() && int32_t(entry->until - world.tick) > 0) enemy.protectedTarget = true;
        }
        vain.erase(std::remove_if(vain.begin(), vain.end(), [&](auto const& e) {
            return int32_t(e.until - world.tick) <= 0 && world.tick - e.seenAt > 30 * TickRate; }), vain.end());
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
    if (world.duke && world.coop && bot.unsupported && world.bossEncounter)
    {
        auto& state = slotStates[slot];
        int const level = ud.volume_number * 64 + ud.level_number;
        if (bossGround && bossGround->level != level) bossGround.reset();
        // Gates open and walls break while the fight goes on.
        if (bot.bossNearby && bot.grounded && !bot.shrunk && int32_t(world.tick - state.groundAt) >= 0)
        {
            auto const found = exploreBossGround(bot.pos, bot.sector);
            // A side room is not where the fight takes place.
            if (!bossGround || found->size >= bossGround->size) bossGround = found;
            state.groundAt = world.tick + 5 * TickRate;
        }
        world.ground = bossGround;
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
        if (world.coop) observeDepths(world, bot, p, slot);
    }
    if (world.duke && bot.unsupported && !bot.bossFight) observeHoldout(world, bot, slot);
    if (world.duke && world.coop && bot.unsupported && !bot.bossFight) observeDuel(world, bot, slot);
    if ((slotStates[slot].ambushAt || bot.unsupported) && bot.thrown && !bot.windingUp && inOwnBlast(p, p.pos, p.cursectnum)
        && std::any_of(bot.threats.begin(), bot.threats.end(), [&](Threat const& t) {
            return t.visible && !t.shrunk && t.health > 0 && distance(t.pos, bot.pos) < ThrowDuel; }))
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
int footing(DukePlayer_t const& p, vec3_t pos, int sectorNum, int width)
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

// A closed sector which keeps turning crushes whoever its walls catch. Go
// around the circle it sweeps, wherever the way leads.
void passRotors(DukePlayer_t const& p, input_t& command)
{
    constexpr double Clearance = 230.;
    for (int i = headspritestat[STAT_EFFECTOR]; i >= 0; i = nextspritestat[i])
    {
        auto const& effect = sprite[i];
        if (effect.lotag != SE_0_ROTATING_SECTOR || !validSector(effect.sectnum) || !E_SpriteIsValid(effect.owner) || effect.sectnum == p.cursectnum) continue;
        auto const& sec = sector[effect.sectnum];
        auto const& pivot = sprite[effect.owner];
        if (sec.lotag == ST_30_ROTATE_RISE_BRIDGE || actor[effect.owner].t_data[0] != 1 || !(sec.extra >> 3)
            || sec.floorz - sec.ceilingz >= (48 << 8)) continue;
        double inner = Unreachable, reach = 0.;
        bool beside = false, blade = true;
        for (int w = sec.wallptr, end = w + sec.wallnum; w < end; ++w)
        {
            blade &= wall[w].nextsector == wall[sec.wallptr].nextsector;
            double const radius = std::hypot(double(wall[w].x) - pivot.x, double(wall[w].y) - pivot.y);
            inner = std::min(inner, radius);
            reach = std::max(reach, radius);
            beside |= wall[w].nextsector == p.cursectnum;
        }
        double x = double(p.pos.x) - pivot.x, y = double(p.pos.y) - pivot.y;
        double const away = std::hypot(x, y);
        // Those within a single room have been taken care of. There may be no
        // other way than between their arms.
        if (!beside || blade || away < std::max(inner, 1.)) continue;
        x /= away, y /= away;
        double const room = away - reach - Clearance;
        double const approach = std::max(0., -(x * (double(p.pos.x) - p.opos.x) + y * (double(p.pos.y) - p.opos.y)));
        if (room > 200. + 4. * approach) continue;
        double const strongest = std::max(std::abs(int(command.fvel)), std::abs(int(command.svel)));
        double u = command.fvel, v = command.svel;
        double const size = std::hypot(u, v);
        if (size >= 1.) u /= size, v /= size;
        double const inward = -(u * x + v * y);
        if (inward <= 0. && room > 0.) continue;
        if (inward > 0.)
        {
            u += inward * x, v += inward * y;
            // Heading for the very middle, follow the way it turns.
            if (std::hypot(u, v) < .15)
            {
                double const side = pivot.ang > 1024 ? -1. : 1.;
                u = -y * side, v = x * side;
            }
        }
        double const push = clamp((200. - room) / 400. + approach / 100., 0., 3.);
        double const along = std::max(std::hypot(u, v), .001);
        u = u / along + x * push, v = v / along + y * push;
        double const longest = std::max({ std::abs(u), std::abs(v), .001 }), drive = std::max<double>(strongest, room < 0. ? BotRunInput : 0);
        command.fvel = int(u / longest * drive);
        command.svel = int(v / longest * drive);
        return;
    }
}

// Whoever drops back into the water comes out at the same place in the room
// underneath. Right across the edge of the pool there is only rock.
void stayOverPool(DukePlayer_t const& p, input_t& command)
{
    constexpr int Margin = 48;
    int const pool = sprite[p.i].sectnum;
    if (p.jetpack_on || !validSector(pool) || sector[pool].lotag != ST_1_ABOVE_WATER) return;
    auto const sinks = [&](double x, double y) {
        for (int i = headspritesect[pool]; i >= 0; i = nextspritesect[i])
        {
            auto const& link = sprite[i];
            if (link.statnum != STAT_TRANSPORT || !E_SpriteIsValid(link.owner) || !validSector(sprite[link.owner].sectnum)) continue;
            auto const& far = sprite[link.owner];
            if (sector[far.sectnum].lotag != ST_2_UNDERWATER) continue;
            for (int side = 0; side < 4; ++side)
            {
                int const u = int(x) + (side & 1 ? Margin : -Margin), v = int(y) + (side & 2 ? Margin : -Margin);
                if (!inside_p(u, v, pool) || !inside_p(u - link.x + far.x, v - link.y + far.y, far.sectnum)) return false;
            }
            return true;
        }
        return true; // Too shallow to dive.
    };
    double x = p.pos.x, y = p.pos.y;
    double const dx = double(p.pos.x) - p.opos.x, dy = double(p.pos.y) - p.opos.y;
    if ((command.bits & BIT(SK_CROUCH)) && (!sinks(x, y) || !sinks(x + dx, y + dy))) command.bits &= ~BIT(SK_CROUCH);
    if (p.on_ground && p.vel.z <= 2048) return;
    int64_t z = p.pos.z, speed = p.vel.z;
    int const surface = getflorzofslope(pool, p.pos.x, p.pos.y);
    for (int tick = 0; tick < 5; ++tick)
    {
        x += dx, y += dy;
        speed = std::min<int64_t>(speed + g_spriteGravity + 80, 4096 + 2048);
        z += speed;
        if (z < surface - PHEIGHT || speed <= 2048) continue;
        // Come down on dry land or well inside.
        if (sinks(x, y)) return;
        int16_t landing = p.cursectnum;
        updatesector(int(x), int(y), &landing);
        if (tick > 2 && validSector(landing) && landing != pool && sector[landing].lotag != ST_1_ABOVE_WATER) return;
        double const longest = std::max({ std::abs(dx), std::abs(dy), .001 });
        if (longest < 8.) return;
        command.fvel = int(-dx / longest * BotRunInput);
        command.svel = int(-dy / longest * BotRunInput);
        return;
    }
}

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

// The key only works on what is level with the eyes, or a little below them. A
// switch above that can be used at the top of a jump.
bool jumpForControl(DukePlayer_t const& p, int controlSprite)
{
    if (!DUKE || !rules::coop() || !E_SpriteIsValid(controlSprite) || p.jetpack_on || sprite[p.i].yrepeat < 32
        || !validSector(p.cursectnum) || sector[p.cursectnum].lotag == ST_2_UNDERWATER || distance(p.pos, sprite[controlSprite].xyz) > 1100.) return false;
    int height = 0;
    int const bottom = sprite[controlSprite].z + spriteheightofs(controlSprite, &height, 1);
    if (!p.on_ground) return p.jumping_counter > 0 && p.pos.z > bottom - height / 2;
    // The knees give way on landing. That is no reason to jump again.
    int const eyes = std::min<int>(p.pos.z, getflorzofslope(p.cursectnum, p.pos.x, p.pos.y) - PHEIGHT);
    return eyes > bottom && eyes - bottom < JumpRise - (1 << 8)
        && bottom - (6 << 8) > getceilzofslope(p.cursectnum, p.pos.x, p.pos.y);
}

// How high the eyes will be after this tick of a jump.
int eyesAhead(DukePlayer_t const& p)
{
    return DUKE && rules::coop() && !p.on_ground && !p.jetpack_on && validSector(p.cursectnum) && sector[p.cursectnum].lotag != ST_2_UNDERWATER
        ? 2 * p.pos.z - p.opos.z : p.pos.z;
}

// The player moves before the game looks for something to use, but it still
// goes by the angle from before the turn. It is easy to miss a switch while
// running past it.
bool controlAhead(DukePlayer_t const& p, int controlSprite)
{
    if (!DUKE || !rules::coop() || !E_SpriteIsValid(controlSprite) || !validSector(p.cursectnum) || sector[p.cursectnum].lotag == ST_2_UNDERWATER) return true;
    vec3_t const next{ 2 * p.pos.x - p.opos.x, 2 * p.pos.y - p.opos.y, eyesAhead(p) };
    int16_t there = p.cursectnum;
    updatesector(next.x, next.y, &there);
    if (!validSector(there)) return true;
    int const angle = normalizeAngle(fix16_to_int(p.q16ang));
    for (int height : { 0, ZOFFSET3, ZOFFSET2 })
    {
        int16_t hitSector = -1, hitWall = -1, hitSprite = -1;
        int32_t nearDistance = 0;
        neartag(next.x, next.y, next.z + height, there, angle, &hitSector, &hitWall, &hitSprite, &nearDistance, 1280, 1, nullptr);
        if (hitSprite >= 0) return hitSprite == controlSprite;
        if (hitWall >= 0 || hitSector >= 0) return false;
    }
    return false;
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
        neartag(p.pos.x, p.pos.y, eyesAhead(p) + height, p.cursectnum, angle,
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
    // Whoever swims doesn't stand on anyone, and can just get out of the way.
    if (validSector(p.cursectnum) && sector[p.cursectnum].lotag == ST_2_UNDERWATER) return -1;
    vec3_t pos = p.pos;
    int32_t ceiling, ceilingHit, floor, floorHit;
    getzrange(&pos, p.cursectnum, &ceiling, &ceilingHit, &floor, &floorHit, 163, CLIPMASK0);
    if ((floorHit & 0xc000) != 0xc000) return -1;
    int const i = floorHit & 0x3fff;
    // Troopers which play dead have no health left but still bear the bot.
    return enemySprite(sprite[i]) ? i : -1;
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

// How far beyond the reach of its blast does a rocket have to burst? It takes a
// moment to leave, and the player keeps running until then. The small rockets
// of the devastator hardly scratch.
double launchMargin(DukePlayer_t const& player, int look, int radius)
{
    constexpr double Widest = 850.;
    constexpr int Flight = 6; // Ticks
    if (!DUKE || !rules::coop()) return Widest;
    double const ahead = ((double(player.pos.x) - player.opos.x) * sintable[(look + 512) & 2047]
                          + (double(player.pos.y) - player.opos.y) * sintable[look & 2047]) / 16384.;
    return std::min(Widest, (radius < g_rpgRadius ? 150. : 450.) + Flight * std::max(0., ahead));
}

bool rocketClearance(DukePlayer_t const& player, vec3_t const& aim, int look, int radius)
{
    if (!radius) return true;
    double const range = distance(player.pos, aim);
    double const safeRange = radius + launchMargin(player, look, radius);
    if (doorClosingAhead(player, look, safeRange)) return false;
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

// How far does a projectile get? The game moves it in long steps, each of them
// at the height it began with, and not along a straight line. That catches the
// top or the sill of a small window. Returns the reach if nothing is in the way.
// In that case, it also tells where the projectile stops otherwise.
struct Impact
{
    vec3_t pos{};
    int16_t sector = -1;
    int hit = 0;
};
double flightRange(DukePlayer_t const& player, vec3_t pos, int16_t sectorNum, int look, int zvel, int size, double reach, int ticks = 0, int speed = RocketSpeed,
                   Impact* impact = nullptr)
{
    constexpr double OwnBody = 256. + 127. + 40.;
    vec3_t const start = pos;
    int const x = (speed * sintable[(look + 512) & 2047]) >> 14, y = (speed * sintable[look & 2047]) >> 14;
    for (double covered = 0.; covered < reach; covered += speed)
    {
        vec3_t next = pos;
        next.z -= 1 << 8;
        int32_t ceiling, ceilingHit, floor, floorHit;
        getzrange(&next, sectorNum, &ceiling, &ceilingHit, &floor, &floorHit, 4, CLIPMASK0);
        // Close to the shooter, who may run along below it, the game ignores the slope of the floor.
        double const x1 = player.pos.x + double(player.pos.x - player.opos.x) * ticks, y1 = player.pos.y + double(player.pos.y - player.opos.y) * ticks;
        ++ticks;
        if (floorHit == (49152 | player.i) || (DUKE && rules::coop() && std::max(std::abs(pos.x - x1), std::abs(pos.y - y1)) < OwnBody))
            floor = std::min(floor, sector[sectorNum].floorz);
        next.z = pos.z - size;
        int const hit = clipmove(&next, &sectorNum, x << 14, y << 14, 8, 4 << 8, 4 << 8, CLIPMASK1);
        // It ends in front of a wall, but right at the body of whoever it hits.
        if (impact) *impact = { (hit & 49152) == 32768 ? pos : vec3_t{ next.x, next.y, clamp(pos.z + zvel / 2, ceiling, floor) }, sectorNum, hit };
        pos.x = next.x, pos.y = next.y;
        if (!validSector(sectorNum) || (hit && hit != (49152 | player.i))) return distance(start, pos);
        pos.z += zvel / 2;
        if (pos.z <= ceiling || pos.z > floor) return distance(start, pos);
        // Someone carried along by a conveyor belt is faster than a rocket, and runs into it.
        if (DUKE && rules::coop())
        {
            double const behindX = player.pos.x + double(player.pos.x - player.opos.x) * ticks - pos.x;
            double const behindY = player.pos.y + double(player.pos.y - player.opos.y) * ticks - pos.y;
            double const along = (behindX * x + behindY * y) / speed, aside = std::abs(behindX * y - behindY * x) / speed;
            if (along > -64. && aside < 300.) return distance(start, pos);
        }
    }
    return reach;
}

// Where will the player be a few ticks from now? Someone who slides along a wall
// keeps the speed towards it, and shoots around its corner all of a sudden.
vec3_t drifted(DukePlayer_t const& player, int ticks, input_t const* command = nullptr)
{
    vec3_t pos = player.pos;
    int16_t sectorNum = player.cursectnum;
    if (ticks <= 0 || !validSector(sectorNum)) return pos;
    auto& body = sprite[player.i];
    auto const cstat = body.cstat;
    body.cstat = 0;
    double x = player.vel.x, y = player.vel.y;
    for (int i = 0; i < ticks && validSector(sectorNum); ++i)
    {
        if (command)
        {
            x = (x + command->fvel * 256.) * player.runspeed / 65536.;
            y = (y + command->svel * 256.) * player.runspeed / 65536.;
        }
        clipmove(&pos, &sectorNum, int(x), int(y), 164, 4 << 8, player.autostep, CLIPMASK0);
        pos.z = player.pos.z;
    }
    body.cstat = cstat;
    return pos;
}

// The muzzle of a rocket or an ice bolt, a few ticks from now.
double flightRange(DukePlayer_t const& player, int ticks, int side, int look, int horizon, bool freeze, double reach, input_t const* command = nullptr,
                   Impact* impact = nullptr)
{
    bool const crystal = DUKE && freeze && player.curr_weapon == SHRINKER_WEAPON;
    vec3_t from = drifted(player, ticks, command);
    from.x += (crystal ? 0 : sintable[(look + 348 + 512) & 2047] / 448) + mulscale14(side, sintable[(look + 1024) & 2047]);
    from.y += (crystal ? 0 : sintable[(look + 348) & 2047] / 448) + mulscale14(side, sintable[(look + 512) & 2047]);
    from.z += player.pyoff + ((freeze ? 6 : 3) << 8) + (player.on_ground ? 0 : (player.pos.z - player.opos.z) * ticks);
    int16_t sectorNum = player.cursectnum;
    updatesector(from.x, from.y, &sectorNum);
    if (!validSector(sectorNum)) return 0.;
    if (crystal) return flightRange(player, from, sectorNum, look, (100 - horizon) * 98, 2 * tilesiz[SHRINKSPARK].y * 28, reach, ticks, ShrinkerSpeed, impact);
    int const size = 2 * tilesiz[freeze ? FREEZEBLAST : RPG].y * (freeze ? 7 : 14);
    return flightRange(player, from, sectorNum, look, (100 - horizon) * 81 - (freeze ? 32 : 0), size, reach, ticks);
}

int horizonOf(DukePlayer_t const& player) { return fix16_to_int(player.q16horiz) + fix16_to_int(player.q16horizoff); }

// A crystal which hits someone does nothing. Only its small blast shrinks, and
// that has to get from there to their feet. A window sill in between protects
// them, even if their upper body leans out of the window.
double blastDistance(Impact const& impact, int target, vec3_t const& feet)
{
    constexpr int Low = 8 << 8, High = 12 << 8;
    double const miss = std::hypot(std::hypot(double(impact.pos.x) - feet.x, double(impact.pos.y) - feet.y), (double(impact.pos.z) - feet.z) / 16.);
    if (sprite[target].statnum == STAT_ZOMBIEACTOR || !validSector(impact.sector) || !validSector(sprite[target].sectnum)) return miss;
    return cansee(feet.x, feet.y, feet.z - Low, sprite[target].sectnum, impact.pos.x, impact.pos.y, impact.pos.z - High, impact.sector) ? miss : Unreachable;
}

// Ice bolts bounce back from a window frame or a railing right in front of the
// player, and a shrink ray gets lost there.
bool boltClear(DukePlayer_t const& player, vec3_t const& target, int id)
{
    bool const ray = player.curr_weapon == SHRINKER_WEAPON;
    double const range = distance(player.pos, target), reach = ray ? range - 400. : std::min(range - 400., 3000.);
    int const look = fix16_to_int(player.q16ang) & 2047;
    for (int side : { -32, 0, 32 })
        if (flightRange(player, 0, side, look, horizonOf(player), true, reach) < reach) return false;
    if (!ray || range < 200.) return true;
    // Does the small blast of a ray which hits the ground in front of them still reach their feet?
    Impact impact;
    return flightRange(player, 0, 0, look, horizonOf(player), true, range + 400., nullptr, &impact) >= range + 400.
        || blastDistance(impact, id, sprite[id].xyz) < 640.;
}

// A hard landing pushes the view down for a moment. Whatever leaves the weapon
// just then goes into the ground.
bool landingSpoilsShot(DukePlayer_t const& p, int ticks)
{
    constexpr int Hard = 6144 >> 1;
    if (p.on_ground || p.jetpack_on || !validSector(p.cursectnum) || sector[p.cursectnum].lotag == ST_2_UNDERWATER) return false;
    int const floor = p.truefz - PHEIGHT;
    int z = p.pos.z, speed = p.vel.z;
    for (int tick = 0; tick <= ticks; ++tick)
    {
        speed = std::min(speed + g_spriteGravity + 80, 4096 + 2048);
        z += speed;
        if (z >= floor) return speed > Hard;
    }
    return false;
}

// How far from the feet of the target does a crystal go off which leaves from
// there in a few ticks?
double crystalMiss(DukePlayer_t const& player, vec3_t const& from, int target, int ticks)
{
    auto const& foe = sprite[target];
    vec3_t const way = drift(target);
    int16_t sectorNum = player.cursectnum;
    updatesector(from.x, from.y, &sectorNum);
    if (!validSector(sectorNum)) return Unreachable;
    vec3_t const then{ foe.x + way.x * ticks, foe.y + way.y * ticks, foe.z };
    auto const lead = leadOffset(from, then, way, ShrinkerSpeed);
    vec3_t const feet{ then.x + lead.x, then.y + lead.y, foe.z };
    double const range = distance(from, feet);
    if (range < 400.) return 0.;
    int const look = getangle(feet.x - from.x, feet.y - from.y);
    double best = Unreachable;
    for (int up : { 8, 16, 24 })
    {
        double const drop = double(from.z) + player.pyoff + (6 << 8) - (feet.z - (up << 8));
        int const horizon = int(clamp(drop * 2. * ShrinkerSpeed / 98. / range + 100., double(HORIZ_MIN), double(HORIZ_MAX)));
        Impact impact;
        // They will have moved until it gets there.
        auto& body = sprite[target];
        vec3_t const now = body.xyz;
        body.x = feet.x, body.y = feet.y;
        vec3_t const muzzle{ from.x, from.y, from.z + player.pyoff + (6 << 8) };
        double const flown = flightRange(player, muzzle, sectorNum, look, (100 - horizon) * 98, 2 * tilesiz[SHRINKSPARK].y * 28, range + 400., ticks, ShrinkerSpeed, &impact);
        body.xyz = now;
        if (flown >= range + 400.) return 0.;
        best = std::min(best, blastDistance(impact, target, feet));
    }
    return best;
}

// The same for a player who moves like that until the wind-up is over.
double crystalMiss(DukePlayer_t const& player, int target, int ticks, input_t const& command)
{
    return crystalMiss(player, drifted(player, ticks, &command), target, ticks);
}

// A crystal takes ten ticks to leave. Whoever backs away in the meantime ends up
// behind a ledge or a window sill, and that's as far as it gets.
void saveCrystal(DukePlayer_t const& player, int target, input_t& command)
{
    constexpr int Launch = 12;
    constexpr double Blast = 600.;
    int const ticks = Launch - player.kickback_pic;
    if (player.curr_weapon != SHRINKER_WEAPON || !player.kickback_pic || ticks < 1 || (!player.on_ground && !player.jetpack_on) || !E_SpriteIsValid(target)
        || sprite[target].xrepeat < SmallestShrinkable || crystalMiss(player, target, ticks, command) < Blast) return;
    double const dx = double(sprite[target].x) - player.pos.x, dy = double(sprite[target].y) - player.pos.y, length = std::max(1., std::hypot(dx, dy));
    double const ax = dx / length * BotRunInput, ay = dy / length * BotRunInput;
    // Keep moving, if possible. Otherwise stay where the shot was fine, or go closer.
    bool const left = command.fvel * -ay + command.svel * ax >= 0.;
    double const sign = left ? 1. : -1.;
    input_t trial = command, best = command;
    double least = crystalMiss(player, target, ticks, command);
    for (auto const& move : { vec2d_t{ -ay * sign, ax * sign }, vec2d_t{ ay * sign, -ax * sign }, vec2d_t{ (ax - ay * sign) * .7, (ay + ax * sign) * .7 },
                              vec2d_t{ (ax + ay * sign) * .7, (ay - ax * sign) * .7 }, vec2d_t{ ax, ay },
                              vec2d_t{ -player.vel.x / (64. * TICSPERFRAME), -player.vel.y / (64. * TICSPERFRAME) } })
    {
        trial.fvel = clamp(int(move.x), -BotRunInput, BotRunInput);
        trial.svel = clamp(int(move.y), -BotRunInput, BotRunInput);
        double const miss = crystalMiss(player, target, ticks, trial);
        if (miss >= least) continue;
        least = miss;
        best = trial;
        if (miss < Blast) break;
    }
    command.fvel = best.fvel, command.svel = best.svel;
}

// The rocket leaves a few ticks after pulling the trigger, and nothing can stop
// it. If something got in the way in the meantime, aim it somewhere else.
void saveLaunch(DukePlayer_t const& player, input_t& command)
{
    constexpr int Launch = 4;
    int const ticks = Launch - player.kickback_pic;
    if (!DUKE || !rules::coop() || player.curr_weapon != RPG_WEAPON || ticks < 1 || ticks >= Launch) return;
    double const safe = g_rpgRadius + 200.;
    int const angle = fix16_to_int(player.q16ang), horizon = horizonOf(player);
    auto const range = [&](int turn, int pitch) {
        double least = safe;
        for (int side : { -16 * ticks, 0, 16 * ticks })
            least = std::min(least, flightRange(player, ticks, side, (angle + turn) & 2047, clamp(horizon + pitch, HORIZ_MIN, HORIZ_MAX), false, least, &command));
        return least;
    };
    int const planned = fix16_to_int(command.q16avel), raised = fix16_to_int(command.q16horz);
    double best = range(planned, raised);
    if (best >= safe) return;
    // Holding still, or slowing down, doesn't spoil the aim.
    double const speed = std::hypot(double(player.vel.x), double(player.vel.y));
    int const fvel = command.fvel, svel = command.svel;
    int keptX = fvel, keptY = svel;
    for (int brake : { 0, 1 })
    {
        double const force = brake && speed > 0. ? std::min(speed / 256., 2560.) / speed : 0.;
        command.fvel = int(-player.vel.x * force);
        command.svel = int(-player.vel.y * force);
        double const reach = range(planned, raised);
        if (reach <= best + 32.) continue;
        best = reach;
        keptX = command.fvel, keptY = command.svel;
        if (best >= safe) break;
    }
    command.fvel = keptX, command.svel = keptY;
    if (best >= safe) return;
    for (int step = 1; step <= 4 * ticks && best < safe; ++step)
        for (auto const& offset : { std::pair<int, int>{ 28 * step, 0 }, { -28 * step, 0 }, { 0, 6 * step }, { 0, -6 * step },
                                    { 28 * step, 6 * step }, { -28 * step, 6 * step } })
        {
            double const reach = range(offset.first, offset.second);
            if (reach <= best + 32.) continue;
            best = reach;
            command.q16avel = fix16_from_int(clamp(offset.first, -112, 112));
            command.q16horz = fix16_from_int(clamp(offset.second, -24, 24));
            if (best >= safe) break;
        }
}

// Don't run after a rocket into its blast. One which hits a monster does twice
// the harm, to everyone around.
void trailRocket(DukePlayer_t const& player, bool grounded, input_t& command)
{
    if (!DUKE || !rules::coop()) return;
    for (int i = headspritestat[STAT_PROJECTILE]; i >= 0; i = nextspritestat[i])
    {
        auto const& s = sprite[i];
        if (s.picnum != RPG || s.owner != player.i || !validSector(s.sectnum)) continue;
        double const ax = sintable[(s.ang + 512) & 2047] / 16384., ay = sintable[s.ang & 2047] / 16384.;
        double const x = double(s.x) - player.pos.x, y = double(s.y) - player.pos.y;
        double const along = x * ax + y * ay, aside = std::abs(x * ay - y * ax);
        bool const small = s.xrepeat < 10; // Those of the devastator.
        double const blast = (small ? g_rpgRadius / 2 : g_rpgRadius) + 150.;
        if (along < 0. || along > blast + (small ? 1000. : 2500.) || aside > 900.) continue;
        // Where will it burst, and how far can the player get until then?
        constexpr double Pace = 165.;
        hitdata_t hit{};
        hitscan(&s.xyz, s.sectnum, sintable[(s.ang + 512) & 2047], sintable[s.ang & 2047], s.zvel * (16384 / std::max<int>(s.xvel, 1)), &hit, CLIPMASK1);
        double const flight = hit.sect < 0 ? 0. : std::hypot(double(hit.x) - s.x, double(hit.y) - s.y);
        double const ticks = flight / std::max(1., s.xvel / 2.);
        bool const body = !small && E_SpriteIsValid(hit.sprite) && enemySprite(sprite[hit.sprite]);
        double burst = along + flight;
        if (body)
        {
            // It comes to meet the rocket, and the player doesn't stop at once.
            auto const step = velocity(sprite[hit.sprite]);
            burst -= ticks * std::max(0., -(step.x * ax + step.y * ay)) + (sprite[hit.sprite].clipdist << 2);
            constexpr double Slide = .8;
            double const pace = std::max(0., ((double(player.pos.x) - player.opos.x) * ax + (double(player.pos.y) - player.opos.y) * ay));
            double const coast = pace * Slide * (1. - std::pow(Slide, std::max(1., ticks))) / (1. - Slide);
            if (burst - coast < blast)
            {
                command.fvel = int(-ax * BotRunInput) + player.fric.x;
                command.svel = int(-ay * BotRunInput) + player.fric.y;
                continue;
            }
        }
        if (!grounded || burst - Pace * ticks > blast) continue;
        double const fvel = command.fvel - player.fric.x, svel = command.svel - player.fric.y;
        double const ahead = fvel * ax + svel * ay;
        if (ahead <= 0.) continue;
        command.fvel -= int(ahead * ax);
        command.svel -= int(ahead * ay);
    }
}

// Follow the rocket the way it would fly from the current aim, which can be
// a little off the ideal line. A door frame, a step or a railing sets it off.
bool launchClear(DukePlayer_t const& player, int radius, double reach = Unreachable)
{
    if (!radius) return true;
    constexpr int LaunchDelay = 4, Margin = 96, Headroom = 6 << 8, RocketSpeed = 644;
    // A wall which has to go only needs an open line of fire.
    int const look = fix16_to_int(player.q16ang) & 2047;
    double const safeRange = std::min(radius + launchMargin(player, look, radius), reach);
    if (doorClosingAhead(player, look, safeRange)) return false;
    int const climb = -(fix16_to_int(player.q16horiz) + fix16_to_int(player.q16horizoff) - 100) * 81;
    for (int ticks : { 0, LaunchDelay })
        for (auto const& offset : { std::pair<int, int>{ -Margin, 0 }, { 0, 0 }, { Margin, 0 }, { 0, -Headroom }, { 0, Headroom } })
        {
            int const side = offset.first, height = offset.second;
            vec3_t from = drifted(player, ticks);
            from.x += sintable[(look + 348 + 512) & 2047] / 448 + mulscale14(side, sintable[(look + 1024) & 2047]);
            from.y += sintable[(look + 348) & 2047] / 448 + mulscale14(side, sintable[(look + 512) & 2047]);
            from.z += height + player.pyoff + (3 << 8) + (player.on_ground ? 0 : (player.pos.z - player.opos.z) * ticks);
            int16_t sectorNum = player.cursectnum;
            updatesector(from.x, from.y, &sectorNum);
            if (sectorNum < 0) continue;
            hitdata_t hit{};
            hitscan(&from, sectorNum, sintable[(look + 512) & 2047], sintable[look], climb * (16384 / RocketSpeed), &hit, CLIPMASK1);
            if (hit.sect >= 0 && distance(player.pos, { hit.x, hit.y, hit.z }) <= safeRange) return false;
        }
    if (!DUKE || !rules::coop() || reach != Unreachable) return true;
    for (int ticks : { 0, LaunchDelay })
        for (int side : { -48, 0, 48 })
            if (flightRange(player, ticks, side, look, horizonOf(player), false, safeRange) < safeRange) return false;
    return true;
}

// Could someone walk into the rocket right after its launch?
bool enemyAhead(DukePlayer_t const& player, int look, int radius)
{
    constexpr int Flight = 6; // Ticks
    bool const big = DUKE && rules::coop() && radius >= g_rpgRadius;
    double const pace = std::max(0., ((double(player.pos.x) - player.opos.x) * sintable[(look + 512) & 2047]
                                      + (double(player.pos.y) - player.opos.y) * sintable[look & 2047]) / 16384.);
    // Hitting a body doubles the strength of the blast.
    double const range = radius + (big ? 150. + 7.5 * pace : launchMargin(player, look, radius));
    for (int i = headspritestat[STAT_ACTOR]; i >= 0; i = nextspritestat[i])
    {
        auto const& s = sprite[i];
        if (s.extra <= 0 || !(s.cstat & CSTAT_SPRITE_BLOCK) || !enemySprite(s)
            || std::abs(int64_t(s.z) - player.pos.z) > (90 << 8)) continue;
        double const x = double(s.x) - player.pos.x, y = double(s.y) - player.pos.y;
        double const along = (x * sintable[(look + 512) & 2047] + y * sintable[look & 2047]) / 16384.;
        double const aside = std::abs(x * sintable[look & 2047] - y * sintable[(look + 512) & 2047]) / 16384.;
        // The rocket bursts as soon as it touches the body, and they come
        // closer while it is on its way.
        double const bulk = s.clipdist << 2;
        auto const step = velocity(s);
        double const closing = -(double(step.x) * sintable[(look + 512) & 2047] + double(step.y) * sintable[look & 2047]) / 16384.;
        double const flight = big ? 4. + along / 322. : double(Flight);
        if (along > 0. && along < range + bulk + flight * std::max(0., closing) && aside < std::max(500., bulk + 200.)) return true;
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
    if (weapon == DEVISTATOR_WEAPON__STATIC)
    {
        // Its rockets spread. From far away half of them would burst on the
        // floor long before they get there. Aim for the body then.
        constexpr double Spread = 256.;
        double const range = distance(muzzle, floor);
        if (zVelocity > 0 && range * Spread / (zVelocity + Spread) > radius * .5) return false;
    }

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

// The rockets of the devastator spread. If the target stands next to a corner,
// aim for its other side, so that fewer of them end up in the wall.
int clearOfCorners(DukePlayer_t const& player, vec3_t const& target, int targetSprite, int look)
{
    constexpr int Spread = 16;
    auto const& enemy = sprite[targetSprite];
    double const range = distance(player.pos, target), halfWidth = std::max<int>(enemy.clipdist, 32) * 4.;
    if (range < 2500.) return look;
    int const widest = int(std::atan2(halfWidth, range) * 1024. / fPI);
    int best = look, most = -1;
    auto const from = rocketMuzzle(player, look, DEVISTATOR_WEAPON__STATIC);
    auto const arrives = [&](int angle) {
        // Where does it pass the target, and does it get that far?
        double const dx = sintable[(angle + 512) & 2047] / 16384., dy = sintable[angle & 2047] / 16384.;
        double const x = double(target.x) - from.x, y = double(target.y) - from.y, along = x * dx + y * dy;
        if (std::abs(x * dy - y * dx) > halfWidth) return false;
        hitdata_t hit{};
        hitscan(&from, player.cursectnum, sintable[(angle + 512) & 2047], sintable[angle & 2047], int((double(target.z) - from.z) * 16384. / std::max(1., along)), &hit, CLIPMASK1);
        return hit.sprite == targetSprite || (hit.sect >= 0 && distance(from, hit.xyz) > along - halfWidth);
    };
    for (int offset : { 0, -1, 1, -2, 2, -3, 3, -4, 4 })
    {
        int const aim = look + offset * widest / 4;
        int hits = 0;
        for (int deviation : { -Spread, -Spread / 2, 0, Spread / 2, Spread }) hits += arrives(aim + deviation);
        if (hits <= most) continue;
        most = hits;
        best = aim;
    }
    return best & 2047;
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

// An enemy right below the surface bears a diver, who pops up again at once.
// Submerge where there is room to sink.
void diveBeside(DukePlayer_t const& p, SlotState& state, input_t& command)
{
    if (!(command.bits & BIT(SK_CROUCH)) || p.jetpack_on || !validSector(p.cursectnum)
        || sector[p.cursectnum].lotag != ST_1_ABOVE_WATER) return;
    int gate = -1;
    for (int i = headspritesect[p.cursectnum]; i >= 0; i = nextspritesect[i])
        if (sprite[i].statnum == STAT_TRANSPORT && sprite[i].lotag == SE_7_TELEPORT && E_SpriteIsValid(sprite[i].owner)
            && validSector(sprite[sprite[i].owner].sectnum) && sector[sprite[sprite[i].owner].sectnum].lotag == ST_2_UNDERWATER)
        {
            gate = i;
            break;
        }
    if (gate < 0) return;
    auto const& below = sprite[sprite[gate].owner];
    auto const taken = [&](int x, int y, int girth) {
        vec3_t pos{ x + below.x - sprite[gate].x, y + below.y - sprite[gate].y, sector[below.sectnum].ceilingz + (7 << 8) };
        int16_t sectorNum = below.sectnum;
        updatesector(pos.x, pos.y, &sectorNum);
        if (!validSector(sectorNum)) return true;
        int32_t ceiling, ceilingHit, floor, floorHit;
        getzrange(&pos, sectorNum, &ceiling, &ceilingHit, &floor, &floorHit, girth, CLIPMASK0);
        return (floorHit & 0xc000) == 0xc000 && floor - pos.z < (24 << 8);
    };
    if (!taken(p.pos.x, p.pos.y, 163))
    {
        // Don't drift back over it before going under.
        if (state.divedAside && currentTick - state.divedAside < 2 * TickRate) command.fvel = command.svel = 0;
        return;
    }
    for (int reach = 200; reach <= 1600; reach += 100)
        for (int way = 0; way < 2048; way += 128)
        {
            int const x = p.pos.x + mulscale14(sintable[(way + 512) & 2047], reach), y = p.pos.y + mulscale14(sintable[way], reach);
            int const edgeX = x + mulscale14(sintable[(way + 512) & 2047], 200), edgeY = y + mulscale14(sintable[way], 200);
            if (inside_p(x, y, p.cursectnum) != 1 || inside_p(edgeX, edgeY, p.cursectnum) != 1 || taken(x, y, 220)) continue;
            runTo(p, { x, y, p.pos.z }, 0., command);
            command.bits &= ~BIT(SK_CROUCH);
            state.divedAside = currentTick;
            return;
        }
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
bool controlAhead(DukePlayer_t const& p, int controlSprite);

// Something unseen can lie between the player and a switch, and catch every
// attempt to use it. Try again from a bit further to the left or to the right.
void stepAside(DukePlayer_t const& p, SlotState& state, Plan const& plan, bool shooting, input_t& command)
{
    if (currentTick >= state.asideUntil)
    {
        // Give the gun for a switch the time to come up.
        if (shooting && (p.curr_weapon != plan.weapon || p.weapon_pos))
        {
            state.stuck = 0;
            return;
        }
        if (state.stuck < 10 || controlAhead(p, plan.controlSprite)) return;
        state.aside = state.aside > 0 ? -1 : 1;
        state.asideUntil = currentTick + 6;
    }
    int const angle = (plan.look + 512 * state.aside) & 2047;
    vec3_t const beside{ p.pos.x + mulscale14(250, sintable[(angle + 512) & 2047]), p.pos.y + mulscale14(250, sintable[angle]), p.pos.z };
    int16_t sec = p.cursectnum;
    updatesector(beside.x, beside.y, &sec);
    if (!validSector(sec) || std::abs(getflorzofslope(sec, beside.x, beside.y) - getflorzofslope(p.cursectnum, p.pos.x, p.pos.y)) > (16 << 8)) return;
    command.fvel = mulscale14(BotRunInput, sintable[(angle + 512) & 2047]) + p.fric.x;
    command.svel = mulscale14(BotRunInput, sintable[angle]) + p.fric.y;
}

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

// Slime only burns the feet of those who stand in it, and a hop takes as far
// as running does. Touch the floor as rarely as possible.
bool hopOverSlime(DukePlayer_t const& p, input_t const& command)
{
    if (!p.on_ground || p.jetpack_on || p.jumping_counter || p.inv_amount[GET_BOOTS] > 0 || !validSector(p.cursectnum)
        || !(command.fvel || command.svel)) return false;
    int const floor = sector[p.cursectnum].floorpicnum;
    // On a ledge above it, the player's feet stay dry.
    if (int64_t(getflorzofslope(p.cursectnum, p.pos.x, p.pos.y)) - p.truefz > (4 << 8)) return false;
    return (floor == FLOORSLIME || floor == HURTRAIL || floor == FLOORPLASMA) && std::abs(int64_t(p.pos.z) - p.truefz) <= PHEIGHT + (2 << 8);
}

// A door that shuts from above or below on someone standing next to it pushes
// them out, and be it into another room which only happens to be there on the map.
void leaveClosingDoor(DukePlayer_t const& p, Plan const& plan, input_t& command)
{
    constexpr double Body = 190.;
    if (p.jetpack_on || !validSector(p.cursectnum) || sprite[p.i].xrepeat < 32) return;
    auto const& here = sector[p.cursectnum];
    for (int w = here.wallptr, end = w + here.wallnum; w < end; ++w)
    {
        int const next = wall[w].nextsector;
        if (!validSector(next)) continue;
        auto const& door = sector[next];
        int const ceiling = GetAnimationGoal(&door.ceilingz), floor = GetAnimationGoal(&door.floorz);
        if (ceiling < 0 && floor < 0) continue;
        int const top = ceiling >= 0 ? g_animateGoal[ceiling] : door.ceilingz, bottom = floor >= 0 ? g_animateGoal[floor] : door.floorz;
        if (bottom - top >= PHEIGHT || bottom - top >= door.floorz - door.ceilingz) continue;
        // Whoever is on the way through still makes it for as long as it is open wide.
        int const speed = (ceiling >= 0 ? std::abs(g_animateVel[ceiling]) : 0) + (floor >= 0 ? std::abs(g_animateVel[floor]) : 0);
        if (plan.portal >= 0 && plan.portal < numwalls && wall[plan.portal].nextsector == next
            && door.floorz - door.ceilingz - speed * 8 > PHEIGHT + (8 << 8)) continue;
        auto const& a = wall[w];
        auto const& b = wall[a.point2];
        double const x = double(b.x) - a.x, y = double(b.y) - a.y, length = x * x + y * y;
        if (length < 1.) continue;
        double const part = clamp(((double(p.pos.x) - a.x) * x + (double(p.pos.y) - a.y) * y) / length, 0., 1.);
        double const dx = p.pos.x - a.x - x * part, dy = p.pos.y - a.y - y * part, apart = std::hypot(dx, dy);
        // Straight back into the room, whose walls run clockwise.
        double const span = std::sqrt(length);
        if (apart >= Body)
        {
            // Pressing against it leads right back under it.
            double const inX = -y / span, inY = x / span;
            double const inward = (double(p.vel.x) * inX + double(p.vel.y) * inY) / (64 * TICSPERFRAME) + (command.fvel - p.fric.x) * inX + (command.svel - p.fric.y) * inY;
            if (!plan.waitingForTransport && apart < Body + 200. && inward < 0.)
            {
                command.fvel = int16_t(clamp(int(command.fvel - inward * inX), -BotRunInput, BotRunInput));
                command.svel = int16_t(clamp(int(command.svel - inward * inY), -BotRunInput, BotRunInput));
            }
            continue;
        }
        command.fvel = int(-y / span * BotRunInput) + p.fric.x;
        command.svel = int(x / span * BotRunInput) + p.fric.y;
        return;
    }
}

// The leaf of a swinging door crushes anyone it catches against a wall. Step
// out of its way in time.
void dodgeSwingingDoor(DukePlayer_t const& p, input_t& command)
{
    constexpr double Body = 190.;
    if (p.jetpack_on || !validSector(p.cursectnum)) return;
    struct Leaf { int sectorNum, turn, ticks; vec2_t pivot; double clearance; std::vector<std::pair<double, double>> path; int pause = 0; };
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
            // It has bumped into someone and waits before it tries again.
            leaves.back().pause = std::max(0, actor[i].t_data[5]);
            Ticks = std::max(Ticks, leaves.back().pause + leaves.back().ticks);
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
        int const back = normalizeAngle(-leaf.turn * clamp(t - leaf.pause, 0, leaf.ticks));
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
    // How long until a leaf touches the player? And how close does it get otherwise?
    double spare = 0.;
    auto const contact = [&](int fvel, int svel) -> double {
        spare = 200.;
        vec3_t pos = p.pos;
        int16_t sectorNum = p.cursectnum;
        int64_t vx = p.vel.x, vy = p.vel.y;
        for (int t = 1; t <= Ticks; ++t)
        {
            vx = ((vx + int64_t(fvel) * (64 * TICSPERFRAME)) * p.runspeed) >> 16;
            vy = ((vy + int64_t(svel) * (64 * TICSPERFRAME)) * p.runspeed) >> 16;
            clipmove(&pos, &sectorNum, int32_t(vx), int32_t(vy), 164, 4 << 8, p.autostep, CLIPMASK0);
            if (!validSector(sectorNum)) return t;
            for (auto const& leaf : leaves)
            {
                double const room = gap(leaf, pos, t);
                if (room < leaf.clearance) return t;
                if (t == Ticks) spare = std::min(spare, room - leaf.clearance);
            }
        }
        return Ticks + 1;
    };
    double const planned = contact(command.fvel, command.svel);
    // There is time to follow the plan as long as a block is not close.
    if (planned > (blocks ? 18 : Ticks)) return;
    int const wanted = getangle(command.fvel, command.svel);
    double best = planned;
    for (int n = 0; n <= 16; ++n)
    {
        int const angle = n * 128;
        int const fvel = n < 16 ? mulscale14(BotRunInput, sintable[(angle + 512) & 2047]) : 0, svel = n < 16 ? mulscale14(BotRunInput, sintable[angle]) : 0;
        // One bump and it comes back. Get clear of it for good rather than just out of the way.
        double const time = contact(fvel, svel);
        double const score = time + (time > Ticks && !blocks ? spare / 50. : 0.) + (n < 16 ? .5 - std::abs(angleDifference(wanted, angle)) / 2048. : 0.);
        if (score <= best) continue;
        best = score;
        command.fvel = fvel + p.fric.x;
        command.svel = svel + p.fric.y;
    }
}

// Returns whether a deadly fall lies ahead.
bool brakeAtHazard(DukePlayer_t const& p, input_t& command, int pool, int jetpackLanding, bool staying = false)
{
    int const sect = p.cursectnum;
    if (static_cast<size_t>(sect) >= hazardRegions.size()) return false;
    // A long fall kills as surely as lava does. Mind the edge during a hop, too.
    // On a bridge of planks or in the air above it, the floor of the sector is that of the pit.
    int support = DUKE && rules::coop() && !p.jetpack_on ? std::min(p.truefz, footing(p, p.pos, p.cursectnum, 163)) : p.truefz;
    // The feet can still rest on the end of a plank with nothing below the rest of the body.
    if (DUKE && rules::coop() && p.on_ground && !p.jetpack_on && int64_t(support) - p.pos.z - PHEIGHT > LongDrop) support = p.pos.z + PHEIGHT;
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
    bool fatal = height && drop > LongDrop && (staying || sector[end].lotag != ST_1_ABOVE_WATER)
        && !warpShafts[end] && (staying || fallDamage(int(drop)) * (sector[end].floorstat & 2 ? 3 : 2) / 2 >= (deadEnds[end] ? 20 : sprite[p.i].extra)); // A slope hurts twice.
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

// Would someone who keeps running this way, and possibly jumps after a few
// ticks, come down beyond the hole ahead? The game carries whoever is fast
// enough over a short gap, and lifts them onto an edge up to a step above.
bool clearsHole(DukePlayer_t const& p, vec3_t pos, int angle, int delay, double speed = -1., int* ticks = nullptr)
{
    int16_t sect = p.cursectnum;
    int const x = sintable[(angle + 512) & 2047], y = sintable[angle & 2047], longest = std::max({ std::abs(x), std::abs(y), 1 });
    double const thrustX = double(x) / longest * BotRunInput * 64. * TICSPERFRAME, thrustY = double(y) / longest * BotRunInput * 64. * TICSPERFRAME;
    double vx = speed < 0. ? p.vel.x : x * speed, vy = speed < 0. ? p.vel.y : y * speed;
    int const level = p.on_ground ? footing(p, pos, sect, 163) : p.pos.z + PHEIGHT;
    int64_t vz = speed < 0. ? p.vel.z : 0;
    int counter = 0;
    bool aloft = false, over = false;
    for (int tick = 0; tick < 48; ++tick)
    {
        if (!validSector(sect)) return false;
        bool const hollow = int64_t(getflorzofslope(sect, pos.x, pos.y)) - level > LongDrop;
        over |= hollow;
        auto& body = sprite[p.i];
        auto const cstat = body.cstat;
        body.cstat = 0;
        int32_t ceiling, ceilingHit, floor, floorHit;
        getzrange(&pos, sect, &ceiling, &ceilingHit, &floor, &floorHit, 163, CLIPMASK0);
        body.cstat = cstat;
        bool const plank = (floorHit & 49152) == 49152;
        if (pos.z < floor - (40 << 8))
        {
            vz = std::min<int64_t>(vz + g_spriteGravity + 80, 4096 + 2048);
            aloft |= floor - level > LongDrop;
        }
        else
        {
            if (aloft) return std::abs(floor - level) <= (24 << 8);
            if (floor - level > (24 << 8)) return false;
            // The edges carry the body all the way across a narrow one.
            if (over && !hollow)
            {
                if (ticks) *ticks = tick;
                return true;
            }
            pos.z += (floor - (40 << 8) - pos.z) >> 1;
            vz = std::max<int64_t>(0, vz - 768);
            if (tick == delay && floor - ceiling > (56 << 8)) counter = 1;
        }
        if (counter && counter < 768)
        {
            vz -= sintable[(2048 - 128 + counter) & 2047] / 12;
            counter += 180;
        }
        else if (counter) counter = 0, vz = 0;
        pos.z += int(vz);
        if (pos.z < ceiling + (4 << 8))
        {
            counter = 0;
            if (vz < 0) vx = vy = 0.;
            vz = 128;
            pos.z = ceiling + (4 << 8);
        }
        // Too far down to get back up.
        if (pos.z + (40 << 8) - level > (24 << 8)) return false;
        vx = (vx + thrustX) * p.runspeed / 65536.;
        vy = (vy + thrustY) * p.runspeed / 65536.;
        vec3_t const last = pos;
        body.cstat = 0;
        clipmove(&pos, &sect, int(vx), int(vy), 164, 4 << 8, plank ? p.autostep_sbw : p.autostep, CLIPMASK0);
        body.cstat = cstat;
        if (tick > 2 && distance(last, pos) < 24.) return false;
    }
    return false;
}

// A grate in the floor breaks as soon as someone fires at whoever stands on it.
struct FlimsyFloors
{
    std::vector<std::pair<int, int>> planks;
    FlimsyFloors(DukePlayer_t const& p)
    {
        for (int i = headspritestat[STAT_DEFAULT]; i >= 0; i = nextspritestat[i])
            if (sprite[i].picnum == GRATE1 && (sprite[i].cstat & (CSTAT_SPRITE_BLOCK | CSTAT_SPRITE_ALIGNMENT)) == (CSTAT_SPRITE_BLOCK | CSTAT_SPRITE_ALIGNMENT_FLOOR)
                && distance(sprite[i].xyz, p.pos) < 2500.)
                planks.emplace_back(i, sprite[i].cstat);
        for (auto const& plank : planks) sprite[plank.first].cstat = 0;
    }
    ~FlimsyFloors() { for (auto const& plank : planks) sprite[plank.first].cstat = plank.second; }
};

// Someone in the air doesn't set off a touch plate. Does a running jump after a
// few ticks lead right over that room? Without one, does the way through the next
// room lead into it?
bool jumpsOver(DukePlayer_t const& p, int room, int angle, int delay, int via = -1)
{
    constexpr int Ahead = 24; // Ticks
    vec3_t pos = p.pos;
    int16_t sect = p.cursectnum;
    int const x = sintable[(angle + 512) & 2047], y = sintable[angle & 2047], longest = std::max({ std::abs(x), std::abs(y), 1 });
    double const thrustX = double(x) / longest * BotRunInput * 64. * TICSPERFRAME, thrustY = double(y) / longest * BotRunInput * 64. * TICSPERFRAME;
    double vx = p.vel.x, vy = p.vel.y;
    int const level = pos.z;
    int64_t vz = 0;
    int counter = 0;
    bool grounded = true, jumped = false, over = false, underway = via < 0 || via == room;
    auto& body = sprite[p.i];
    for (int tick = 0; tick < (delay < 0 ? Ahead : 60); ++tick)
    {
        if (!validSector(sect)) return false;
        auto const cstat = body.cstat;
        body.cstat = 0;
        int32_t ceiling, ceilingHit, floor, floorHit;
        getzrange(&pos, sect, &ceiling, &ceilingHit, &floor, &floorHit, 163, CLIPMASK0);
        body.cstat = cstat;
        int const height = floor - (40 << 8) - pos.z;
        over |= sect == room;
        underway |= sect == via;
        if (!counter && grounded && height > 0)
        {
            // Run down a slope, or off an edge.
            if ((sector[sect].floorstat & 2) && height <= (16 << 8)) pos.z += height;
            else grounded = false;
        }
        if (!counter && !grounded)
        {
            vz = std::min<int64_t>(vz + g_spriteGravity + 80, 4096 + 2048);
            grounded = pos.z + vz >= floor - (40 << 8);
            if (grounded) vz = 0;
        }
        if (grounded)
        {
            if (sect == room) return delay < 0 && underway;
            if (jumped) return over && std::abs(floor - (40 << 8) - level) < LongDrop && sector[sect].lotag != ST_1_ABOVE_WATER
                && (static_cast<size_t>(sect) >= hazardRegions.size() || hazardRegions[sect] != HazardRegion::Inside);
            pos.z += (floor - (40 << 8) - pos.z) / 2;
            if (tick == delay && floor - ceiling > (56 << 8)) counter = 1, jumped = true, grounded = false;
        }
        if (counter && counter < 768)
        {
            vz -= sintable[(2048 - 128 + counter) & 2047] / 12;
            counter += 180;
        }
        else if (counter) counter = 0, vz = 0;
        pos.z += int(vz);
        if (pos.z < ceiling + (4 << 8))
        {
            counter = 0;
            if (vz < 0) vx = vy = 0.;
            vz = 128;
            pos.z = ceiling + (4 << 8);
        }
        vx = (vx + thrustX) * p.runspeed / 65536.;
        vy = (vy + thrustY) * p.runspeed / 65536.;
        body.cstat = 0;
        clipmove(&pos, &sect, int(vx), int(vy), 164, 4 << 8, p.autostep, CLIPMASK0);
        body.cstat = cstat;
    }
    return false;
}

// Touching down on the plate is no better than walking onto it. Hold back in the
// air, and jump over it from the ground.
void landShort(DukePlayer_t const& p, input_t& command)
{
    if (p.on_ground || p.jetpack_on || p.jumping_counter || sprite[p.i].yrepeat < 32 || !validSector(p.cursectnum)
        || sector[p.cursectnum].lotag == ST_2_UNDERWATER) return;
    int const heading = std::hypot(double(command.fvel), double(command.svel)) < 200. ? getangle(p.vel.x, p.vel.y) : getangle(command.fvel, command.svel);
    for (int room : trapRooms())
    {
        if (room == p.cursectnum || !jumpsOver(p, room, heading, -1)) continue;
        int const back = getangle(-p.vel.x, -p.vel.y);
        for (int offset : { 0, 256, -256, 512, -512 })
        {
            int const angle = (back + offset) & 2047;
            if (jumpsOver(p, room, angle, -1)) continue;
            int const x = sintable[(angle + 512) & 2047], y = sintable[angle], longest = std::max({ std::abs(x), std::abs(y), 1 });
            command.fvel = int(double(x) / longest * BotRunInput);
            command.svel = int(double(y) / longest * BotRunInput);
            return;
        }
    }
}

// Leave the battlelords where they are instead of walking into the trap.
bool skipTrap(DukePlayer_t const& p, SlotState& state, Plan const& plan, input_t const& command)
{
    if (plan.portal < 0 || plan.portal >= numwalls || !validSector(wall[plan.portal].nextsector)) return false;
    int const heading = getangle(command.fvel, command.svel);
    for (int room : trapRooms())
    {
        if (room == p.cursectnum || !jumpsOver(p, room, heading, -1, wall[plan.portal].nextsector)) continue;
        for (int offset : { 0, 48, -48, 112, -112, 176, -176 })
            for (int delay : { 1, 0, 2 })
            {
                int const angle = (heading + offset) & 2047;
                if (!jumpsOver(p, room, angle, delay)) continue;
                state.leapAngle = angle;
                state.leapDelay = delay;
                state.leapAt = currentTick;
                state.leapTicks = 2 * TickRate;
                state.leapAloft = false;
                return true;
            }
    }
    return false;
}

// Cross a hole in the way instead of stopping in front of it, and stick to that
// in midair whatever happens in the meantime.
bool crossHole(DukePlayer_t const& p, SlotState& state, Plan const& plan, input_t const& command, int pool)
{
    if (state.leapAngle >= 0)
    {
        if (int(currentTick - state.leapAt) < state.leapTicks && sprite[p.i].extra > 0 && !(state.leapAloft && p.on_ground)) return true;
        state.leapAngle = -1;
    }
    if (!p.on_ground || p.jetpack_on || p.jumping_counter || sprite[p.i].yrepeat < 32 || !validSector(p.cursectnum)
        || sector[p.cursectnum].lotag == ST_1_ABOVE_WATER || sector[p.cursectnum].lotag == ST_2_UNDERWATER
        || (plan.portal < 0 && plan.pickupSprite < 0 && plan.objective < 0)
        || (plan.leapAhead && distance(p.pos, plan.approach) < 1000.)) return false;
    double const longest = std::hypot(double(command.fvel), double(command.svel));
    if (longest < 1000.) return false;
    if (state.alone && skipTrap(p, state, plan, command)) return true;
    FlimsyFloors const without(p);
    input_t probe = command;
    // It doesn't matter what is at the bottom of it.
    brakeAtHazard(p, probe, pool, -1);
    if (probe.fvel == command.fvel && probe.svel == command.svel) return false;
    int const heading = getangle(command.fvel, command.svel);
    for (int offset : { 0, 24, -24, 48, -48, 80, -80, 112, -112 })
        for (int delay : { -1, 0, 1, 2 })
        {
            int const angle = (heading + offset) & 2047;
            int ticks = 2 * TickRate;
            if (!clearsHole(p, p.pos, angle, delay, -1., &ticks)) continue;
            state.leapAngle = angle;
            state.leapDelay = delay;
            state.leapAt = currentTick;
            state.leapTicks = ticks;
            state.leapAloft = false;
            return true;
        }
    return false;
}

void driveLeap(DukePlayer_t const& p, SlotState const& state, input_t& command)
{
    int const x = sintable[(state.leapAngle + 512) & 2047], y = sintable[state.leapAngle & 2047], longest = std::max({ std::abs(x), std::abs(y), 1 });
    command.fvel = int(double(x) / longest * BotRunInput);
    command.svel = int(double(y) / longest * BotRunInput);
    int const ticks = int(currentTick - state.leapAt);
    command.bits &= ~(BIT(SK_JUMP) | BIT(SK_CROUCH));
    if (state.leapDelay >= 0 && ticks >= state.leapDelay && ticks < state.leapDelay + 8 && (p.on_ground || p.jumping_counter)) command.bits |= BIT(SK_JUMP);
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

// Where would a pipebomb thrown from below the water go? It keeps its speed when it
// breaks the surface, and bounces off walls and the floor. Follows the movement of
// the real one. How close does it get to the target once the detonator is ready?
double bombFlight(vec3_t const& from, int sectorNum, int angle, int horizon, int hold, vec3_t const& target)
{
    constexpr int Ready = 19, Longest = 150, Span = 24;
    int speed = 140 + (hold << 5), rise = -512 - (horizon - 100) * 20, bounces = 0, walls = 0;
    vec3_t pos{ from.x + (sintable[(angle + 512) & 2047] >> 6), from.y + (sintable[angle & 2047] >> 6), from.z };
    int16_t sect = int16_t(sectorNum);
    bool out = false;
    double closest = Unreachable;
    std::array<double, Span> recent;
    recent.fill(4000.);
    for (int tick = 0; tick < Longest; ++tick)
    {
        int const pace = std::abs(rise), lotag = sector[sect].lotag;
        if (pace && ((lotag == ST_2_UNDERWATER && pos.z < sector[sect].ceilingz + pace) || (lotag == ST_1_ABOVE_WATER && pos.z > sector[sect].floorz - pace)))
            for (int i = headspritesect[sect]; i >= 0; i = nextspritesect[i])
            {
                if (sprite[i].statnum != STAT_TRANSPORT || !E_SpriteIsValid(sprite[i].owner) || sprite[i].owner == i) continue;
                // Back in the water, it is of no use, and too close.
                if (lotag == ST_1_ABOVE_WATER) return closest < Unreachable ? closest : double(Unreachable);
                auto const& exit = sprite[sprite[i].owner];
                pos.x += exit.x - sprite[i].x;
                pos.y += exit.y - sprite[i].y;
                pos.z = sector[exit.sectnum].floorz - pace;
                sect = exit.sectnum;
                out = true;
                break;
            }
        bool const wet = sector[sect].lotag == ST_2_UNDERWATER;
        int const floor = getflorzofslope(sect, pos.x, pos.y), ceiling = getceilzofslope(sect, pos.x, pos.y);
        if (pos.z < floor - 256)
        {
            if (wet && rise > 3122) rise = 3144;
            rise = rise < 6144 ? rise + (wet ? g_spriteGravity / 6 : g_spriteGravity) : 6144;
            pos.z += rise;
        }
        if (pos.z >= floor - 256) pos.z = floor - 256, rise = 0;
        if (sector[sect].lotag != ST_1_ABOVE_WATER && pos.z >= floor - 256 && bounces < 3)
        {
            rise = -((4 - bounces) << 8);
            if (wet) rise >>= 2;
            ++bounces;
        }
        if (pos.z < ceiling) pos.z = ceiling + (3 << 8), rise = 0;
        if (speed > 0)
        {
            vec3_t at{ pos.x, pos.y, pos.z - 2 * tilesiz[HEAVYHBOMB].y * 9 };
            int16_t end = sect;
            // Nobody can rely on the target to be there and stop it.
            int const hit = clipmove(&at, &end, ((speed * sintable[(angle + 512) & 2047]) >> 14) << 13, ((speed * sintable[angle & 2047]) >> 14) << 13,
                                     0, 4 << 8, 4 << 8, CLIPMASK0 & 0xffff);
            pos.x = at.x;
            pos.y = at.y;
            if (validSector(end)) sect = end;
            speed = std::max(0, speed - (wet ? 15 : 5));
            if ((hit & 49152) == 32768)
            {
                auto const& side = wall[hit & (MAXWALLS - 1)];
                int const along = getangle(wall[side.point2].x - side.x, wall[side.point2].y - side.y);
                angle = ((along << 1) - angle) & 2047;
                speed >>= 1;
                if (++walls > 2) break;
            }
        }
        int const next = pos.z + rise / 2;
        if (next > ceiling && next <= floor) pos.z = next;
        if (sector[sect].lotag == ST_1_ABOVE_WATER && !rise) break;
        if (!out || tick < Ready) continue;
        // The target moves as well. A short moment nearby doesn't help.
        double const range = std::hypot(distance(pos, target), (double(pos.z) - target.z) / 16.);
        bool const rests = !speed && bounces >= 3;
        if (rests) recent.fill(range);
        else recent[tick % Span] = range;
        closest = std::min(closest, std::accumulate(recent.begin(), recent.end(), 0.) / Span);
        if (rests) break;
    }
    return closest;
}

int bossSprite()
{
    if (!DUKE) return -1;
    for (int i = headspritestat[STAT_ACTOR]; i >= 0; i = nextspritestat[i])
        if (bossTile(sprite[i].picnum) && !sprite[i].pal && sprite[i].extra > 0 && sprite[i].xrepeat && validSector(sprite[i].sectnum)) return i;
    return -1;
}

// Nobody can be shot at or stepped on through the surface of the water, but a
// pipebomb gets out. Once the launchers are empty, that is the safest way to
// finish a boss off.
void observeDepths(Snapshot const& world, BotState& bot, DukePlayer_t const& p, int slot)
{
    auto& depths = slotStates[slot].depths;
    int const boss = bossSprite();
    bool const live = ownBomb(p);
    bool const wanted = boss >= 0 && !bot.shrunk && !bot.jetpack && !bot.down && !bot.out && bot.health > 0
        && !armed(bot, world.weaponIds[DEVISTATOR_WEAPON__STATIC]) && !armed(bot, world.weaponIds[RPG_WEAPON__STATIC])
        && ((usableAmmo(bot, world.weaponIds[HANDBOMB_WEAPON__STATIC]) >= (depths.link >= 0 ? 1 : 3)) || (live && depths.link >= 0))
        && int32_t(world.tick - depths.restUntil) >= 0;
    if (bot.bossNearby) depths.metAt = world.tick;
    if (!wanted || !depths.metAt || (depths.link < 0 && world.tick - depths.metAt > 30 * TickRate))
    {
        depths.link = -1;
        return;
    }
    if (depths.link < 0)
    {
        double nearest = Unreachable;
        for (int i = headspritestat[STAT_TRANSPORT]; i >= 0; i = nextspritestat[i])
        {
            auto const& link = sprite[i];
            if (!validSector(link.sectnum) || sector[link.sectnum].lotag != ST_1_ABOVE_WATER || !E_SpriteIsValid(link.owner) || link.owner == i
                || !validSector(sprite[link.owner].sectnum) || sector[sprite[link.owner].sectnum].lotag != ST_2_UNDERWATER) continue;
            if (distance(link.xyz, sprite[boss].xyz) > 11000. || std::abs(link.z - sprite[boss].z) > (128 << 8) || world.rooms[link.sectnum].damaging) continue;
            double const range = distance(link.xyz, bot.pos);
            if (range < nearest) nearest = range, depths.link = i;
        }
        if (depths.link < 0) return;
        depths.boss = boss;
        depths.hasStand = false;
        depths.failures = 0;
        depths.since = world.tick;
    }
    bot.depths = sprite[depths.link].sectnum;
    bot.depthsPos = world.rooms[bot.depths].center;
}

// Take part in the fight from below: stay just under the surface, throw, wait until
// the bomb is next to the boss, and set it off. Come up only to breathe.
void fightFromDepths(DukePlayer_t const& p, SlotState& state, input_t& command)
{
    auto& depths = state.depths;
    if (!state.alone || depths.link < 0 || !E_SpriteIsValid(depths.link) || !E_SpriteIsValid(sprite[depths.link].owner) || !validSector(p.cursectnum)) return;
    int const boss = bossSprite();
    if (boss < 0) return;
    auto const& above = sprite[depths.link];
    auto const& below = sprite[above.owner];
    int const pool = above.sectnum, water = below.sectnum;
    vec2_t const shift{ above.x - below.x, above.y - below.y };
    bool const submerged = sector[p.cursectnum].lotag == ST_2_UNDERWATER;
    if (p.jetpack_on || (submerged ? distance(p.pos, below.xyz) > 6000. : p.cursectnum != pool)) return;
    auto const roomy = [&](int x, int y, int margin) {
        for (int side = 0; side < 4; ++side)
        {
            int const u = x + (side & 1 ? margin : -margin), v = y + (side & 2 ? margin : -margin);
            if (!inside_p(u, v, pool) || !inside_p(u - shift.x, v - shift.y, water)) return false;
        }
        return true;
    };
    vec3_t const target{ sprite[boss].x, sprite[boss].y, sprite[boss].z };
    if (!depths.hasStand || (!p.kickback_pic && currentTick - depths.standAt > 4 * TickRate && depths.tries > 200))
    {
        // Below a place from which there is a free way to the boss.
        double best = -Unreachable;
        vec2_t low{ INT32_MAX, INT32_MAX }, high{ INT32_MIN, INT32_MIN };
        for (int w = sector[pool].wallptr, end = w + sector[pool].wallnum; w < end; ++w)
        {
            low.x = std::min(low.x, wall[w].x), low.y = std::min(low.y, wall[w].y);
            high.x = std::max(high.x, wall[w].x), high.y = std::max(high.y, wall[w].y);
        }
        int const step = std::max(192, std::max(high.x - low.x, high.y - low.y) / 16);
        bool const again = depths.hasStand;
        depths.hasStand = false;
        for (int x = low.x + step / 2; x < high.x; x += step)
            for (int y = low.y + step / 2; y < high.y; y += step)
            {
                if (!roomy(x, y, 200)) continue;
                double const range = std::hypot(double(x) - target.x, double(y) - target.y);
                if (range < 1900.) continue; // It has to come up for air there.
                vec3_t const at{ x, y, sector[pool].floorz - (24 << 8) };
                double score = -.3 * std::hypot(double(x) - shift.x - p.pos.x, double(y) - shift.y - p.pos.y);
                for (int side : { -96, 0, 96 })
                {
                    double const ax = double(target.y - y) / range * side, ay = double(x - target.x) / range * side;
                    if (visible(at, pool, { int(target.x + ax * 4.), int(target.y + ay * 4.), target.z - (24 << 8) }, sprite[boss].sectnum)) score += 1500.;
                }
                if (again && std::hypot(double(x) - shift.x - depths.stand.x, double(y) - shift.y - depths.stand.y) < 300.) score -= 2500.;
                if (score <= best) continue;
                best = score;
                depths.stand = { x - shift.x, y - shift.y, 0 };
                depths.hasStand = true;
            }
        depths.standAt = currentTick;
        depths.tries = 0;
        depths.best = {};
        if (!depths.hasStand || ++depths.failures > 4)
        {
            depths.link = -1;
            depths.restUntil = currentTick + 30 * TickRate;
            return;
        }
    }
    bool const live = ownBomb(p);
    if (live && submerged && inOwnBlast(p, p.pos, p.cursectnum)) return; // It fell back in. Get away from it first.
    command.bits = 0;
    command.fvel = command.svel = 0;
    vec2_t const spot = submerged ? vec2_t{ depths.stand.x, depths.stand.y } : vec2_t{ depths.stand.x + shift.x, depths.stand.y + shift.y };
    double const dx = double(spot.x) - p.pos.x, dy = double(spot.y) - p.pos.y, off = std::hypot(dx, dy);
    if (off > 24.)
    {
        double const thrust = BotRunInput * std::min(1., off / 200.) / off;
        command.fvel = int(dx * thrust);
        command.svel = int(dy * thrust);
    }
    if (!submerged)
    {
        if (roomy(p.pos.x, p.pos.y, 170)) command.bits |= BIT(SK_CROUCH);
    }
    else
    {
        int const depth = p.pos.z - getceilzofslope(p.cursectnum, p.pos.x, p.pos.y);
        bool const breathless = p.airleft < 40 && p.inv_amount[GET_SCUBA] <= 0;
        if (breathless ? off < 300. : depth > (15 << 8)) command.bits |= BIT(SK_JUMP);
        else if (depth < (10 << 8)) command.bits |= BIT(SK_CROUCH);
    }
    int look = getangle(target.x - shift.x - p.pos.x, target.y - shift.y - p.pos.y), horizon = 200;
    if (!submerged) look = getangle(target.x - p.pos.x, target.y - p.pos.y);
    auto const near = [&](vec3_t const& pos) { return std::hypot(distance(pos, target), (double(pos.z) - target.z) / 16.); };
    if (live && !p.kickback_pic)
    {
        double range = Unreachable;
        bool rests = true;
        for (int i = headspritestat[STAT_ACTOR]; i >= 0; i = nextspritestat[i])
        {
            auto const& bomb = sprite[i];
            if (bomb.picnum != HEAVYHBOMB || bomb.owner != p.i || !bomb.xrepeat) continue;
            range = std::min(range, near(bomb.xyz));
            rests &= !bomb.xvel;
        }
        // It walks up and down over there, so one which lies close enough can wait a little for it.
        bool const passing = range > depths.nearest + 30. && range < 1650.;
        depths.nearest = std::min(depths.nearest, range);
        if (!rests) depths.restsAt = currentTick;
        if (p.curr_weapon == HANDREMOTE_WEAPON && !p.weapon_pos
            && (range < 750. || passing || (rests && currentTick - depths.restsAt > (range < 3000. ? 2 * TickRate : 0)) || currentTick - state.thrownAt > 6 * TickRate)) command.bits |= BIT(SK_FIRE);
        depths.tries = 0;
        depths.best = {};
    }
    else if (p.curr_weapon == HANDBOMB_WEAPON && submerged && p.ammo_amount[HANDBOMB_WEAPON] > 0)
    {
        depths.nearest = Unreachable;
        auto& best = depths.best;
        if (!p.kickback_pic && off < 80.)
        {
            for (int n = 0; n < 12; ++n, ++depths.tries)
            {
                // All over the place at first, then around the best one so far.
                WaterThrow shot;
                int const seed = depths.tries * 7919;
                if (depths.tries < 120 || best.closest > 3000.)
                    shot = { look + (seed % 33 - 16) * 12, 130 + (seed / 33) % 8 * 24, (seed / 264) % 10, Unreachable };
                else
                    shot = { best.angle + seed % 11 - 5, best.horizon + (seed / 11) % 7 * 4 - 12, best.hold + (seed / 77) % 3 - 1, Unreachable };
                shot.angle &= 2047;
                shot.horizon = clamp(shot.horizon, HORIZ_MIN, HORIZ_MAX);
                shot.hold = clamp(shot.hold, 0, 9);
                vec3_t const ahead{ p.pos.x + mulscale14(700, sintable[(shot.angle + 512) & 2047]), p.pos.y + mulscale14(700, sintable[shot.angle]), p.pos.z };
                int16_t there = p.cursectnum;
                updatesector(ahead.x, ahead.y, &there);
                // Right in front of a wall, it comes back.
                if (!validSector(there) || !visible(p.pos, p.cursectnum, ahead, there)) continue;
                shot.closest = bombFlight(p.pos, p.cursectnum, shot.angle, shot.horizon, shot.hold, target);
                if (shot.closest < best.closest) best = shot;
            }
        }
        if (best.closest < Unreachable) look = best.angle, horizon = best.horizon;
        bool const aimed = std::abs(angleDifference(fix16_to_int(p.q16ang), look)) <= 3 && std::abs(horizon - fix16_to_int(p.q16horiz) - fix16_to_int(p.q16horizoff)) <= 3;
        if (p.kickback_pic ? p.kickback_pic < 12 && p.kickback_pic != 6 && p.hbomb_hold_delay < best.hold
                           : !p.weapon_pos && aimed && off < 80. && p.airleft > 40 && ((best.closest < 600. && depths.tries > 60) || (best.closest < 1500. && depths.tries >= 240)))
        {
            command.bits |= BIT(SK_FIRE);
            depths.failures = 0;
        }
    }
    else if (!live && p.curr_weapon != HANDBOMB_WEAPON && p.curr_weapon != HANDREMOTE_WEAPON && !p.interface_toggle_flag && !p.kickback_pic)
        command.bits |= uint32_t(HANDBOMB_WEAPON + 1) << SK_WEAPON_BITS;
    int const turn = angleDifference(fix16_to_int(p.q16ang), look), pitch = horizon - fix16_to_int(p.q16horiz) - fix16_to_int(p.q16horizoff);
    command.q16avel = fix16_from_int(clamp(turn, -112, 112));
    command.q16horz = fix16_from_int(clamp(pitch, -24, 24));
}

// The way leads over a deadly drop. With a jetpack, float out and sink down.
void flyDown(DukePlayer_t const& p, SlotState& state, bool edge, input_t& command)
{
    constexpr uint32_t Patience = 12 * TickRate;
    if (!p.jetpack_on)
    {
        if (edge && state.plan.portal >= 0 && !state.plan.climb && p.on_ground
            && p.inv_amount[GET_JETPACK] > (int32_t(state.desperateUntil - currentTick) > 0 ? 200 : AbyssFuel)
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

// The way through a room is planned on the map, but a bridge or a railing in
// the air can be in the way of the jetpack. Fly over it, or below it.
void flyAround(DukePlayer_t const& p, SlotState& state, input_t& command)
{
    constexpr int Step = 16 << 8;
    constexpr double Ahead = 512.;
    if (!state.alone || !p.jetpack_on || p.on_ground || !validSector(p.cursectnum))
    {
        state.hoverAt = 0;
        state.flyOverUntil = currentTick;
        return;
    }
    if (int32_t(state.flyOverUntil - currentTick) <= 0)
    {
        double const speed = std::hypot(double(command.fvel), command.svel);
        if (speed < BotRunInput / 2 || !state.hoverAt || distance(p.pos, state.hoverPos) > 200. || std::abs(p.pos.z - state.hoverPos.z) > (12 << 8))
        {
            state.hoverPos = p.pos;
            state.hoverAt = currentTick;
            return;
        }
        if (currentTick - state.hoverAt < 20) return;
        state.flyOver = { command.fvel / speed, command.svel / speed };
        state.flyOverUntil = currentTick + 4 * TickRate;
        state.hoverAt = 0;
    }
    auto const& way = state.flyOver;
    auto const open = [&](int z, vec2d_t const& way) {
        vec3_t to{ p.pos.x, p.pos.y, z };
        int16_t end = p.cursectnum;
        clipmove(&to, &end, int32_t(way.x * Ahead) << 14, int32_t(way.y * Ahead) << 14, 164, 4 << 8, 4 << 8, CLIPMASK0);
        return (to.x - p.pos.x) * way.x + (to.y - p.pos.y) * way.y > Ahead * .8;
    };
    // Past the obstacle, go on as planned.
    double const wish = std::hypot(double(command.fvel), command.svel);
    if (wish >= BotRunInput / 2 && distance(p.pos, state.hoverPos) > 300. && open(p.pos.z, { command.fvel / wish, command.svel / wish }))
    {
        state.flyOverUntil = currentTick;
        return;
    }
    vec3_t pos = p.pos;
    int32_t ceiling, ceilingHit, floor, floorHit;
    getzrange(&pos, p.cursectnum, &ceiling, &ceilingHit, &floor, &floorHit, 163, CLIPMASK0);
    int target = INT32_MAX;
    for (int off = 0; off < 40 && target == INT32_MAX; ++off)
        for (int sign : { -1, 1 })
        {
            int const z = p.pos.z + sign * off * Step;
            if (z < ceiling + (12 << 8) || z > floor - PHEIGHT || !open(z, way)) continue;
            target = z;
            break;
        }
    command.bits &= ~(BIT(SK_JUMP) | BIT(SK_CROUCH) | BIT(SK_JETPACK));
    double ahead = target == INT32_MAX ? -1. : std::abs(target - p.pos.z) < Step ? 1. : 0.;
    if (ahead == 0.) command.bits |= BIT(target < p.pos.z ? SK_JUMP : SK_CROUCH);
    command.fvel = int(way.x * ahead * BotRunInput) + (ahead ? p.fric.x : 0);
    command.svel = int(way.y * ahead * BotRunInput) + (ahead ? p.fric.y : 0);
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

// Crouching in shallow water can leave the eyes below the floor of a duct in
// its bank. Come up a little to climb in.
bool sunkBelowDuct(DukePlayer_t const& p, input_t const& command)
{
    double const speed = std::hypot(double(command.fvel), command.svel);
    if (!DUKE || !rules::coop() || p.jetpack_on || speed < 1. || !validSector(p.cursectnum)
        || sector[p.cursectnum].lotag != ST_1_ABOVE_WATER) return false;
    int16_t beyond = p.cursectnum;
    updatesector(p.pos.x + int(command.fvel * 280. / speed), p.pos.y + int(command.svel * 280. / speed), &beyond);
    if (!validSector(beyond) || beyond == p.cursectnum) return false;
    auto const& duct = sector[beyond];
    return duct.floorz - duct.ceilingz >= (24 << 8) && duct.floorz - duct.ceilingz < PHEIGHT
        && duct.floorz < sector[p.cursectnum].floorz && p.pos.z > duct.floorz - p.autostep_sbw - (2 << 8);
}

// Does anything about an opening and the rooms on both sides of it change?
uint32_t openingShape(int portal)
{
    uint32_t sum = 1;
    auto const add = [&](int value) { sum = sum * 16777619u ^ uint32_t(value); };
    if (portal < 0 || portal >= numwalls) return 0;
    for (int n : { sectorofwall(portal), int(wall[portal].nextsector) })
    {
        if (!validSector(n)) return 0;
        for (int w = sector[n].wallptr, end = w + sector[n].wallnum; w < end; ++w)
        {
            add(wall[w].x), add(wall[w].y);
            if (validSector(wall[w].nextsector)) add(sector[wall[w].nextsector].floorz), add(sector[wall[w].nextsector].ceilingz);
        }
    }
    return sum;
}

// An opening can be wide enough and still have a wall right behind it. Is there
// any way for the player's body to get through, no matter what else is in the way?
bool tooTight(DukePlayer_t const& p, int portal)
{
    constexpr int Step = 80, Side = 17, Room = 40 << 8;
    if (portal < 0 || portal >= numwalls || !validSector(p.cursectnum) || p.jetpack_on) return false;
    int const beyond = wall[portal].nextsector;
    int const before = sectorofwall(portal);
    if (!validSector(beyond) || !validSector(before) || p.cursectnum == beyond) return false;
    for (int n : { before, beyond })
        if (sector[n].floorz - sector[n].ceilingz < Room || sector[n].lotag == ST_2_UNDERWATER || sector[n].lotag == ST_1_ABOVE_WATER) return false;
    if (std::abs(sector[beyond].floorz - sector[before].floorz) > JumpRise) return false;
    auto const& from = wall[portal];
    auto const& to = wall[from.point2];
    vec3_t const centre{ (from.x + to.x) / 2, (from.y + to.y) / 2, p.pos.z };
    if (distance(p.pos, centre) > Step * (Side / 2)) return false;
    struct Place { vec3_t pos; int16_t room; };
    std::vector<Place> places{ { p.pos, p.cursectnum } };
    std::array<bool, Side * Side> seen{};
    auto const cell = [&](vec3_t const& at) {
        int const x = int(std::floor(double(at.x - centre.x) / Step + .5)) + Side / 2, y = int(std::floor(double(at.y - centre.y) / Step + .5)) + Side / 2;
        return x < 0 || y < 0 || x >= Side || y >= Side ? -1 : y * Side + x;
    };
    for (size_t n = 0; n < places.size() && places.size() < 256; ++n)
        for (int a = 0; a < 2048; a += 256)
        {
            Place next = places[n];
            next.pos.z = getflorzofslope(next.room, next.pos.x, next.pos.y) - PHEIGHT;
            clipmove(&next.pos, &next.room, sintable[(a + 512) & 2047] * Step, sintable[a] * Step, 164, 4 << 8, JumpRise, 0);
            if (next.room == beyond) return false;
            int const at = validSector(next.room) ? cell(next.pos) : -1;
            if (at < 0 || seen[at]) continue;
            seen[at] = true;
            places.push_back(next);
        }
    return true;
}

// It isn't always the fault of the way out the bot is heading for. It may have come
// through that one before, and have been pushed back by the next one. Which of them
// can't be passed at all?
int tightPortal(DukePlayer_t const& p, SlotState const& state, uint32_t tick)
{
    if (!DUKE || !state.alone) return -1;
    if (tooTight(p, state.plan.portal)) return state.plan.portal;
    if (tick - state.previousPortalAt < 3 * TickRate && tooTight(p, state.previousPortal)) return state.previousPortal;
    return -1;
}

void retryPortalLater(SlotState& state, int portal, uint32_t tick, bool tight = false)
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
    entry->shape = tight ? openingShape(portal) : 0;
    if (tight) entry->count = 6;
    int const patience = DUKE && rules::coop() ? std::min(entry->count, tight ? 6 : 4) : 0;
    // The body won't fit any better later on, unless the opening changes.
    entry->until = tick + (tight ? 30 * 60 * TickRate : (std::max(loop ? 3 : 1, 1 << patience)) * NavigationRetryDelay);
    ++entry->count;
}

void setAside(std::vector<Failure>& failures, int id, uint32_t tick, uint32_t delay)
{
    auto entry = std::find_if(failures.begin(), failures.end(), [id](Failure const& f) { return f.id == id; });
    if (entry == failures.end()) entry = failures.insert(failures.end(), Failure{ id });
    entry->until = tick + (delay << std::min(entry->count, 3));
    ++entry->count;
}

// The place near a spot which is farthest from the edges of its room.
vec3_t roomiest(int room, vec3_t const& spot)
{
    constexpr int Step = 96, Enough = 260;
    auto const& sec = sector[room];
    vec3_t best = spot;
    double most = -1.;
    for (int dx = -4; dx <= 4; ++dx)
        for (int dy = -4; dy <= 4; ++dy)
        {
            vec3_t const at{ spot.x + dx * Step, spot.y + dy * Step, spot.z };
            if (!inside_p(at.x, at.y, room)) continue;
            double clearance = Enough;
            for (int w = sec.wallptr, end = w + sec.wallnum; w < end; ++w)
            {
                auto const& a = wall[w];
                auto const& b = wall[a.point2];
                clearance = std::min(clearance, segmentDistance({ a.x, a.y, 0 }, { b.x, b.y, 0 }, at.x, at.y));
            }
            double const score = clearance - .25 * std::hypot(double(dx), double(dy)) * Step;
            if (score > most) most = score, best = at;
        }
    return best;
}

// A running jump easily carries the player past a narrow landing, and the way
// there may be over a pit. Follow the flight to its end, and steer for the
// middle of the landing if there would be no floor to come down or stop on.
void landOn(DukePlayer_t const& p, Plan const& plan, input_t& command)
{
    int const landing = plan.jumpTo;
    if (!validSector(landing) || p.jetpack_on) return;
    vec3_t const goal = roomiest(landing, plan.approach);
    auto const stop = [&] {
        command.fvel = preciseMovement(p.pos.x, goal.x, p.vel.x, false) + p.fric.x;
        command.svel = preciseMovement(p.pos.y, goal.y, p.vel.y, false) + p.fric.y;
    };
    double const keep = p.runspeed / 65536., push = 64. * TICSPERFRAME;
    // Where does the player stop after touching down?
    auto const stopped = [&](double x, double y, double vx, double vy) {
        for (int i = 0; i < 20 && std::hypot(vx, vy) > 20. * 16384.; ++i)
        {
            double const largest = std::max(std::abs(vx), std::abs(vy));
            vx = (vx - vx / largest * BotRunInput * push) * keep;
            vy = (vy - vy / largest * BotRunInput * push) * keep;
            x += vx / 16384.;
            y += vy / 16384.;
        }
        // Stay clear of an edge to fall off.
        if (!inside_p(int(x), int(y), landing)) return false;
        int const here = getflorzofslope(landing, int(x), int(y));
        for (int w = sector[landing].wallptr, end = w + sector[landing].wallnum; w < end; ++w)
        {
            auto const& a = wall[w];
            auto const& b = wall[a.point2];
            if (validSector(a.nextsector) && int64_t(getflorzofslope(a.nextsector, a.x, a.y)) - here > LongDrop
                && segmentDistance({ a.x, a.y, 0 }, { b.x, b.y, 0 }, int(x), int(y)) < 164.) return false;
        }
        return true;
    };
    if (p.on_ground)
    {
        if (!plan.jump && p.cursectnum == landing) stop();
        return;
    }
    int const floor = getflorzofslope(landing, goal.x, goal.y) - (40 << 8);
    int64_t z = p.pos.z, vz = p.vel.z;
    int counter = p.jumping_counter, ticks = 0;
    bool above = false;
    constexpr int Longest = 60;
    for (; ticks < Longest; ++ticks)
    {
        vz = std::min<int64_t>(vz + g_spriteGravity + 80, 4096 + 2048);
        above |= z < floor;
        if (above && !counter && z + vz >= floor) break;
        if (counter && counter < 1024 + 256)
        {
            vz -= sintable[(2048 - 128 + counter) & 2047] / 12;
            counter += 180;
        }
        else if (counter) counter = 0, vz = 0;
        z += vz;
        if (!counter && !above && vz > 0) return;
    }
    if (ticks == Longest) return;
    ticks += 2; // It takes another moment to come to rest on the floor.
    double x = p.pos.x, y = p.pos.y, vx = p.vel.x, vy = p.vel.y;
    double glide = 0., drift = 0., reach = 0., pace = 0.;
    for (int i = 0; i < ticks; ++i)
    {
        vx = (vx + command.fvel * push) * keep;
        vy = (vy + command.svel * push) * keep;
        x += vx / 16384.;
        y += vy / 16384.;
        glide = i ? glide * keep : keep;
        drift += glide / 16384.;
        pace = (pace + push) * keep;
        reach += pace / 16384.;
    }
    // Still short of the middle, or room to stop: carry on at full speed.
    if ((goal.x - x) * vx + (goal.y - y) * vy > 0. || (inside_p(int(x), int(y), landing) && stopped(x, y, vx, vy))) return;
    command.fvel = int(clamp((goal.x - p.pos.x - p.vel.x * drift) / reach, -double(BotRunInput), double(BotRunInput)));
    command.svel = int(clamp((goal.y - p.pos.y - p.vel.y * drift) / reach, -double(BotRunInput), double(BotRunInput)));
}

// Bobbing in water or sliding along a wall can look like progress. Limit the
// total time spent on a way out of the current room without ever taking it.
void limitAttempts(DukePlayer_t const& p, SlotState& state, int sect, uint32_t tick)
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
    int const tight = tightPortal(p, state, tick);
    if (tight >= 0)
    {
        retryPortalLater(state, tight, tick, true);
        return;
    }
    int slots = MaxFailedPortals - 2;
    for (int w = sector[sect].wallptr, end = w + sector[sect].wallnum; w < end && slots; ++w)
        if (wall[w].nextsector == next && w != plan.portal)
        {
            retryPortalLater(state, w, tick);
            --slots;
        }
    retryPortalLater(state, plan.portal, tick);
}

// Another goal may take over halfway to an item and lead back to where the
// item looks better again. After passing the same room for the fourth time,
// do without it for a while.
void limitPickupReturns(SlotState& state, int sect, uint32_t tick)
{
    auto& passes = state.pickupPasses;
    passes.erase(std::remove_if(passes.begin(), passes.end(), [tick](PickupPass const& pass) { return tick - pass.at > 60 * TickRate; }), passes.end());
    for (auto& pass : passes)
        if (pass.sector != sect && !pass.left) pass.leftAt = tick, pass.left = true;
    int const pickup = state.plan.pickupSprite;
    if (!E_SpriteIsValid(pickup) || state.plan.targetId >= 0) return;
    auto const pass = std::find_if(passes.begin(), passes.end(), [&](PickupPass const& p) { return p.pickup == pickup && p.sector == sect; });
    if (pass == passes.end())
    {
        passes.push_back({ pickup, sect, 1, tick, tick, false });
        return;
    }
    // Walking along the border between two rooms doesn't count.
    bool const back = pass->left && tick - pass->leftAt > 2 * TickRate;
    pass->left = false;
    pass->at = tick;
    if (!back || ++pass->count < 4) return;
    setAside(state.failedPickups, pickup, tick, 180 * TickRate);
    passes.erase(std::remove_if(passes.begin(), passes.end(), [pickup](PickupPass const& p) { return p.pickup == pickup; }), passes.end());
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

// Which objective comes first can depend on where the bot is, and then it goes
// back and forth without ever getting to any. See one of them through.
void decideOnObjective(SlotState& state, uint32_t tick)
{
    constexpr uint32_t Memory = 90 * TickRate;
    int const objective = state.plan.objective;
    auto& choices = state.choices;
    if (!state.alone || !E_SpriteIsValid(objective) || state.plan.targetId >= 0
        || (!choices.empty() && choices.back().first == objective)) return;
    choices.erase(std::remove_if(choices.begin(), choices.end(), [&](auto const& choice) {
        return tick - choice.second > Memory || int32_t(state.newsAt - choice.second) > 0; }), choices.end());
    choices.push_back({ objective, tick });
    if (std::count_if(choices.begin(), choices.end(), [&](auto const& choice) { return choice.first == objective; }) < 4) return;
    for (auto const& choice : choices)
    {
        int const other = choice.first;
        // Leaving the level always comes first.
        if (other == objective || !E_SpriteIsValid(other) || sprite[other].picnum == NUKEBUTTON || uint16_t(sprite[other].lotag) == 65535) continue;
        auto const known = std::find_if(state.failedObjectives.begin(), state.failedObjectives.end(), [&](Failure const& f) { return f.id == other; });
        if (known == state.failedObjectives.end() || int32_t(known->until - tick) <= 0) setAside(state.failedObjectives, other, tick, 60 * TickRate);
    }
    choices.clear();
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
                || range <= (rules::coop() ? mineLaunchRange(weapon.second, g_rpgRadius)
                                           : projectileSplashRadius(weapon.second, g_rpgRadius) + 850.)) continue;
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
    if (state.plan.lastResort) state.lastObjectiveAt = state.aimlessUntil = currentTick;
    auto const uses = std::find_if(state.controlUses.begin(), state.controlUses.end(), [tag](auto const& entry) { return entry.first == tag; });
    if (uses == state.controlUses.end()) state.controlUses.emplace_back(tag, 1);
    else if (used == state.usedControls.end() || currentTick - used->second > TickRate) ++uses->second;
    if (used != state.usedControls.end()) used->second = currentTick;
    else
    {
        state.usedControls.emplace_back(tag, currentTick);
        int running = 0;
        if (!sendsTrains(tag, running)) state.rides.clear();
    }
}

void watchControl(SlotState& state)
{
    int const i = state.plan.controlSprite;
    if (!DUKE || !rules::coop() || !E_SpriteIsValid(i)) return;
    state.pressed.sprite = i;
    state.pressed.picture = sprite[i].picnum;
    state.pressed.tag = state.plan.controlTag;
    state.pressed.at = currentTick;
}

// A press can go unnoticed, e.g. while turning or pushed aside, and a shot at
// a switch can miss. Look at it, and forget having used it if it did not change.
void confirmControl(SlotState& state, DukePlayer_t const& p)
{
    auto& pressed = state.pressed;
    if (pressed.sprite < 0 || currentTick - pressed.at < TickRate / 5) return;
    int running = 0;
    bool const trains = sendsTrains(pressed.tag, running);
    if (trains && running && currentTick - pressed.at < TickRate) return;
    // Swiping a card takes a moment and doesn't change how the switch looks.
    if (E_SpriteIsValid(pressed.sprite) && switchAccessMask(sprite[pressed.sprite]) > 0
        ? !p.access_incs && ++pressed.tries < 5
        : E_SpriteIsValid(pressed.sprite) && (sprite[pressed.sprite].picnum == pressed.picture || (trains && !running))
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
    // An ordinary door makes no difference anywhere else.
    auto const& plan = state.plan;
    int const door = plan.controlSprite >= 0 || plan.panelWall >= 0 || plan.controlTag > 0 ? -1 : validSector(plan.doorSector) ? plan.doorSector
        : plan.portal >= 0 && plan.portal < numwalls ? wall[plan.portal].nextsector : -1;
    for (auto& failed : state.failedPortals)
        if (int32_t(failed.until - currentTick) > 0 && !failed.shape && (door < 0 || (failed.id >= 0 && failed.id < numwalls
            && (wall[failed.id].nextsector == door || sectorofwall(failed.id) == door)))) failed.until = currentTick;
}

void advance(SlotState& state, int visit, uint32_t tick)
{
    if (visit <= state.furthest) return;
    state.furthest = visit;
    state.advancedAt = state.newsAt = state.gainedAt = tick;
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
        if (!visit)
        {
            visit = ++state.discoveries;
            state.newsAt = tick;
        }
        if (visit <= state.known) advance(state, visit, tick);
        // What is left of the way of the previous life doesn't matter anymore once
        // this one has led to more places than that where nobody has been before.
        else if (state.discoveries - state.known >= std::max(4, state.known - state.furthest)) advance(state, state.known, tick);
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

    // Again and again it falls off the ledge from where it should leap.
    if (DUKE && state.alone && validSector(sectorNum) && validSector(state.lastSector)
        && sector[sectorNum].floorz - sector[state.lastSector].floorz > LongDrop)
    {
        int const ledge = state.lastSector;
        bool const intended = plan.portal >= 0 && plan.portal < numwalls && wall[plan.portal].nextsector == sectorNum;
        if (!intended && std::any_of(leaps.begin(), leaps.end(), [&](auto const& leap) { return leap.first == ledge; }))
        {
            auto entry = std::find_if(state.falls.begin(), state.falls.end(), [&](auto const& fall) { return fall.first == ledge; });
            if (entry == state.falls.end()) entry = state.falls.insert(state.falls.end(), { ledge, 0 });
            if (++entry->second >= 3)
            {
                entry->second = 0;
                for (auto const& leap : leaps) if (leap.first == ledge) retryPortalLater(state, leap.second, tick);
            }
        }
    }

    if (sectorNum == state.enteredFrom && tick - state.enteredAt < TickRate)
        state.immediateReturns = std::min(state.immediateReturns + 1, 4u);
    else state.immediateReturns = 0;
    // Each of two rooms can look like part of the shorter way from the other
    // one. After walking to and fro time and again, try another way out.
    if (DUKE && rules::coop())
    {
        state.pacing = sectorNum == state.enteredFrom && tick - state.enteredAt < 3 * TickRate && plan.targetId < 0 ? state.pacing + 1 : 0;
        if (state.pacing >= 10 && plan.portal >= 0 && plan.portal < numwalls && wall[plan.portal].nextsector == sectorNum)
        {
            retryPortalLater(state, plan.portal, tick);
            state.pacing = 0;
        }
    }
    // What draws the bot back through a teleporter can lose out to something else
    // as soon as it is on the other side. Forget about it for a while then.
    if (DUKE && state.alone && validSector(sectorNum) && validSector(state.lastSector))
    {
        auto const& sec = sector[state.lastSector];
        bool adjacent = false;
        for (int w = sec.wallptr, end = w + sec.wallnum; w < end; ++w) adjacent |= wall[w].nextsector == sectorNum;
        if (!adjacent)
        {
            bool const back = sectorNum == state.warp.from && state.lastSector == state.warp.to && tick - state.warp.at < 10 * TickRate;
            state.warp.returns = back ? state.warp.returns + 1 : 0;
            if (!back) state.warp.pickup = -1;
            if (plan.pickupSprite >= 0) state.warp.pickup = plan.pickupSprite;
            state.warp.from = state.lastSector;
            state.warp.to = sectorNum;
            state.warp.at = tick;
            if (state.warp.returns >= 4 && state.warp.pickup >= 0)
            {
                setAside(state.failedPickups, state.warp.pickup, tick, 90 * TickRate);
                state.warp.returns = 0;
            }
        }
    }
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
    trackMonsters();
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
                state.restocked = false;
                state.advancedAt = state.revivedAt = state.newsAt = state.gainedAt = tick;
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
            if (DUKE && state.alone && validSector(player.cursectnum))
            {
                auto& shrinking = state.shrinking;
                bool const small = health > 0 && sprite[player.i].xrepeat < 32;
                auto const& sec = sector[player.cursectnum];
                if (small && !shrinking.small) shrinking.used = false, shrinking.found = state.discoveries;
                if (small && sec.floorz - sec.ceilingz < PHEIGHT) shrinking.used = true;
                if (!small && shrinking.small)
                    shrinking.wasted = state.discoveries > shrinking.found ? 0 : shrinking.wasted + !shrinking.used;
                shrinking.small = small;
            }
            if (health > 0 && state.health > 0 && validSector(player.cursectnum))
                trackPortalEntry(state, player.cursectnum, tick);
            else
            {
                state.immediateReturns = 0;
                state.lastSector = state.enteredFrom = state.enteredBy = state.entryPickup = -1;
            }
            state.health = health;
            if (DUKE && rules::coop() && health > 0 && validSector(player.cursectnum)) limitAttempts(player, state, player.cursectnum, tick);
        }
        if (DUKE && rules::coop() && player.cursectnum >= 0 && sprite[player.i].extra > 0)
        {
            limitPickupAttempts(state, pos, tick);
            if (state.alone) limitPickupReturns(state, player.cursectnum, tick);
            decideOnObjective(state, tick);
            if (state.plan.portal >= 0 && state.plan.portal != state.recentPortal)
            {
                state.previousPortal = state.recentPortal;
                state.previousPortalAt = tick;
                state.recentPortal = state.plan.portal;
            }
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
                setAside(state.failedPickups, pickup, tick, 3 * NavigationRetryDelay);
            }
        }
        else if (tick - state.pickupProgress > NavigationRetryDelay) state.nearbyPickup = -1;
        // Trying a switch from the left and from the right looks like progress as
        // well. If it doesn't work after a while, it is out of reach from here.
        int const control = state.plan.controlSprite;
        if (DUKE && rules::coop() && state.plan.open && control >= 0 && control == state.plan.objective && state.plan.targetId < 0
            && E_SpriteIsValid(control) && distance(pos, sprite[control].xyz) < 1500.)
        {
            // Someone too small to reach it only has to wait for a moment.
            bool const small = state.alone && sprite[player.i].yrepeat < 34 && validSector(player.cursectnum)
                && sector[player.cursectnum].floorz - sector[player.cursectnum].ceilingz >= PHEIGHT;
            if (small) state.lastProgress = tick;
            if (small || control != state.facedControl || tick - state.facedAt > 2 * TickRate || tick - state.usedDoorAt < 2 * TickRate)
                state.facedControl = control, state.facedSince = tick;
            state.facedAt = tick;
            if (tick - state.facedSince >= 6 * TickRate)
            {
                setAside(state.failedObjectives, control, tick, 60 * TickRate);
                state.facedControl = -1;
            }
        }
        // Neither is it the fault of the next way out that the bot stood in cover before.
        bool const settled = DUKE && rules::coop() && state.plan.portal < 0 && state.plan.objective < 0 && state.plan.pickupSprite < 0;
        if ((DUKE && rules::coop() && player.on_crane >= 0) || settled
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
            {
                int const tight = tightPortal(player, state, tick);
                retryPortalLater(state, tight >= 0 ? tight : state.plan.portal, tick, tight >= 0);
            }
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
    addSprings(snapshot);
    if (snapshot.coop) addLayouts(snapshot);
    if (snapshot.coop) addRims(snapshot);
    if (snapshot.duke && snapshot.coop) addCarousels(snapshot), addRings(snapshot);
    if (snapshot.coop) addObjectives(snapshot);
    if (DUKE && snapshot.coop)
        snapshot.objectives.erase(std::remove_if(snapshot.objectives.begin(), snapshot.objectives.end(), [&snapshot](Objective const& objective) {
            return objective.task == Task::Switch && (objective.gate == GateUse::Ordinary || objective.gate == GateUse::WallSwitch)
                && shutsOut(snapshot, objective.sector, objective.tag); }), snapshot.objectives.end());
    deadEnds.assign(numsectors, false);
    leaps.clear();
    if (snapshot.coop && snapshot.duke)
        for (size_t n = 0; n < snapshot.rooms.size(); ++n)
            for (auto const& way : snapshot.rooms[n].portals)
                if (way.passage == Passage::Leap || way.passage == Passage::LedgeJump) leaps.emplace_back(int(n), way.id);
    if (snapshot.coop && snapshot.duke) markDeadEnds(snapshot), markWaysOut(snapshot);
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
        if (sprite[i].extra > 0 && enemySprite(sprite[i]) && validSector(sprite[i].sectnum)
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
        if (sprite[i].extra > 0 && enemySprite(sprite[i]) && std::abs(int64_t(sprite[i].z) - p.truefz) <= PHEIGHT)
            solids.push_back({ sprite[i].xyz, 164. + (sprite[i].clipdist << 2) });
    // Anything in motion can come closer. Enemies surely will.
    double const Margin = hunted ? 1000. : 320.;
    auto const clearance = [&](vec3_t const& pos) {
        double least = Margin;
        for (auto const& solid : solids)
            least = std::min(least, std::max(std::abs(double(pos.x) - solid.pos.x), std::abs(double(pos.y) - solid.pos.y)) - solid.reach);
        return least;
    };
    // There is no room to grow in a low passage, no matter how empty it is.
    bool const low = sec.floorz - sec.ceilingz < PHEIGHT;
    double best = low ? -Unreachable : clearance(p.pos);
    if (best >= Margin) return;
    vec3_t spot = p.pos;
    int way = -1;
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
        spot = pos;
        way = direction(p.pos, pos);
    }
    // At least the plan leads out of there.
    if (low && way < 0) return;
    plan.open = false;
    plan.precise = true;
    plan.approach = spot;
    if (way >= 0) plan.move = way;
}

// A new gun ends up in the player's hands right away, whatever they are doing.
bool newGun(DukePlayer_t const& p, int i)
{
    auto const& s = sprite[i];
    if (!s.xrepeat || (s.cstat & 32768) || !validSector(s.sectnum)) return false;
    static std::pair<int, int> const guns[] = { { SHOTGUNSPRITE, SHOTGUN_WEAPON }, { CHAINGUNSPRITE, CHAINGUN_WEAPON }, { RPGSPRITE, RPG_WEAPON },
        { DEVISTATORSPRITE, DEVISTATOR_WEAPON }, { SHRINKERSPRITE, SHRINKER_WEAPON }, { FREEZESPRITE, FREEZE_WEAPON },
        { TRIPBOMBSPRITE, TRIPBOMB_WEAPON }, { HEAVYHBOMB, HANDBOMB_WEAPON }, { FIRSTGUNSPRITE, PISTOL_WEAPON } };
    return std::any_of(std::begin(guns), std::end(guns), [&](auto const& gun) { return s.picnum == gun.first && !(p.gotweapon & BIT(gun.second)); });
}

// Run around shells which wait for somebody to come near.
void shunShells(DukePlayer_t const& p, Plan const& plan, SlotState& state, input_t& command)
{
    constexpr double Alert = 3500., Trigger = 844. + 60., Clear = 1000.;
    constexpr int Horizon = 14; // Ticks
    if (sprite[p.i].extra <= 0 || !validSector(p.cursectnum) || (!command.fvel && !command.svel && !p.vel.x && !p.vel.y)) return;
    std::vector<int> shells;
    for (int i = headspritestat[STAT_ACTOR]; i >= 0; i = nextspritestat[i])
        if (restingShell(i) && distance(sprite[i].xyz, p.pos) < Alert) shells.push_back(i);
    // Having to change back to the right weapon in front of a battlelord is just as deadly.
    bool const busy = state.alone && E_SpriteIsValid(plan.targetId) && (smallLord(plan.targetId) || sprite[plan.targetId].picnum == COMMANDER)
        && p.curr_weapon == plan.weapon && !p.weapon_pos && p.ammo_amount[p.curr_weapon] > 0
        && (p.curr_weapon == SHRINKER_WEAPON || p.curr_weapon == RPG_WEAPON || p.curr_weapon == DEVISTATOR_WEAPON);
    if (busy)
        for (int status : { STAT_DEFAULT, STAT_ACTOR, STAT_ZOMBIEACTOR })
            for (int i = headspritestat[status]; i >= 0; i = nextspritestat[i])
                if (i != plan.pickupSprite && distance(sprite[i].xyz, p.pos) < Alert && newGun(p, i)) shells.push_back(i);
    if (shells.empty()) return;
    // They don't measure the distance as the crow flies.
    auto const gap = [](vec3_t const& a, vec3_t const& b) {
        return std::abs(double(a.x) - b.x) + std::abs(double(a.y) - b.y) + std::abs(double(a.z) - b.z + (28 << 8)) / 16.; };
    auto& body = sprite[p.i];
    auto const cstat = body.cstat;
    int touched = -1;
    auto const closest = [&](double fvel, double svel, bool detour) {
        vec3_t pos = p.pos;
        int16_t sect = p.cursectnum;
        double vx = p.vel.x, vy = p.vel.y, least = Unreachable;
        for (int t = 0; t < Horizon; ++t)
        {
            vx = (vx + fvel * 64. * TICSPERFRAME) * p.runspeed / 65536.;
            vy = (vy + svel * 64. * TICSPERFRAME) * p.runspeed / 65536.;
            vec3_t const before = pos;
            clipmove(&pos, &sect, int(vx), int(vy), 164, 4 << 8, p.autostep, CLIPMASK0);
            vx = (double(pos.x) - before.x) * 16384., vy = (double(pos.y) - before.y) * 16384.;
            pos.z = p.pos.z;
            // There is no need to look beyond a ledge, but don't run over one because of them.
            if (!validSector(sect) || int64_t(getflorzofslope(sect, pos.x, pos.y)) - p.truefz > LongDrop) return detour ? -1. : least;
            for (int i : shells)
            {
                // Getting away from one is always right.
                double const now = gap(pos, sprite[i].xyz);
                if (now < least && now < gap(p.pos, sprite[i].xyz)) least = now, touched = i;
            }
        }
        return least;
    };
    body.cstat = 0;
    double const start = closest(command.fvel, command.svel, false);
    if (start < Trigger && touched >= 0)
    {
        int const shell = touched, heading = getangle(command.fvel, command.svel);
        int chosen = -1;
        double best = Unreachable;
        for (int angle = 0; angle < 2048; angle += 128)
        {
            int const x = sintable[(angle + 512) & 2047], y = sintable[angle], longest = std::max({ std::abs(x), std::abs(y), 1 });
            double const least = closest(double(x) / longest * BotRunInput, double(y) / longest * BotRunInput, true);
            double const turn = std::abs(angleDifference(heading, angle));
            if (least >= Clear && turn < best) best = turn, chosen = angle;
        }
        if (chosen >= 0)
        {
            int const x = sintable[(chosen + 512) & 2047], y = sintable[chosen], longest = std::max({ std::abs(x), std::abs(y), 1 });
            command.fvel = int(double(x) / longest * BotRunInput);
            command.svel = int(double(y) / longest * BotRunInput);
        }
        auto entry = std::find_if(state.propTime.begin(), state.propTime.end(), [&](auto const& e) { return e.first == shell; });
        if (entry == state.propTime.end()) entry = state.propTime.insert(state.propTime.end(), { shell, 0 });
        if (restingShell(shell) && (chosen < 0 || best >= 640.)) ++entry->second;
    }
    body.cstat = cstat;
}

// The boss of a level crushes whoever comes within its reach, whatever their
// health. Would the player get that close to it soon? Then run elsewhere.
void shunBoss(DukePlayer_t const& p, SlotState& state, input_t& command)
{
    constexpr double Alert = 4800., Charge = 140.;
    double safe = 1900.; // Its reach is 1280, even through a wall.
    // A corner is the farthest away from it for the moment, but there is no way
    // out any more. Look far enough ahead to get past it in time.
    int const horizon = state.alone ? 40 : 14, lead = state.alone ? 8 : 14, stride = state.alone ? 2 : 1; // Ticks
    if (sprite[p.i].extra <= 0 || p.jetpack_on || !validSector(p.cursectnum)) return;
    int boss = -1;
    double nearest = Alert;
    for (int i = headspritestat[STAT_ACTOR]; i >= 0; i = nextspritestat[i])
    {
        auto const& s = sprite[i];
        if (!bossTile(s.picnum) || (s.pal && s.picnum != BOSS4) || s.extra <= 0 || !(s.cstat & CSTAT_SPRITE_BLOCK)) continue;
        double const range = distance(s.xyz, p.pos);
        if (range < nearest) nearest = range, boss = i;
    }
    if (boss < 0) return;
    auto const& s = sprite[boss];
    double const pace = s.xvel > 32 ? Charge : Charge / 2.;
    auto& body = sprite[p.i];
    auto const cstat = body.cstat;
    bool apart = false;
    // Afterwards go straight on, or around it to either side.
    auto const closest = [&](double fvel, double svel, int side) {
        vec3_t pos = p.pos;
        int16_t sect = p.cursectnum;
        double vx = p.vel.x, vy = p.vel.y, least = Unreachable;
        // It can't get through a closed door either.
        vec3_t chaser{ s.x, s.y, s.z - (32 << 8) };
        int16_t chaserSector = s.sectnum;
        int const floor = p.truefz;
        for (int i = 0; i < horizon; i += stride)
        {
            if (side && i >= lead)
            {
                double const ax = double(pos.x) - chaser.x, ay = double(pos.y) - chaser.y, bx = ax * .3 - ay * side, by = ay * .3 + ax * side;
                double const longest = std::max({ std::abs(bx), std::abs(by), 1. });
                fvel = bx / longest * BotRunInput, svel = by / longest * BotRunInput;
            }
            double mx = 0., my = 0.;
            for (int k = 0; k < stride; ++k)
            {
                vx = (vx + fvel * 64. * TICSPERFRAME) * p.runspeed / 65536.;
                vy = (vy + svel * 64. * TICSPERFRAME) * p.runspeed / 65536.;
                mx += vx, my += vy;
            }
            vec3_t const before = pos;
            clipmove(&pos, &sect, int(mx), int(my), 164, 4 << 8, p.autostep, CLIPMASK0);
            // Nobody keeps their speed after running into a wall.
            if (state.alone) vx = (double(pos.x) - before.x) * 16384. / stride, vy = (double(pos.y) - before.y) * 16384. / stride;
            pos.z = p.pos.z;
            if (!validSector(sect) || int64_t(getflorzofslope(sect, pos.x, pos.y)) - floor > LongDrop) return -1.;
            double const dx = double(pos.x) - chaser.x, dy = double(pos.y) - chaser.y, gap = std::hypot(dx, dy), step = std::min(gap, pace * stride) / std::max(gap, 1.);
            if (validSector(chaserSector))
                clipmove(&chaser, &chaserSector, int(dx * step * 16384.), int(dy * step * 16384.), s.clipdist << 2, 4 << 8, 4 << 8, CLIPMASK0);
            least = std::min(least, distance(pos, chaser));
        }
        apart = validSector(chaserSector) && !cansee(chaser.x, chaser.y, chaser.z, chaserSector, pos.x, pos.y, pos.z, sect);
        // Safe for the moment, but it would come after the player and block the way out.
        if (state.alone && bossGround && bossGround->at(pos) > std::max(1000, bossGround->at(p.pos))) least = std::min(least, 1500.);
        return least;
    };
    auto const solid = s.cstat;
    body.cstat = sprite[boss].cstat = 0;
    auto const farthest = [&](double fvel, double svel) {
        double least = closest(fvel, svel, 0);
        for (int side : { state.bossSide, -state.bossSide })
        {
            if (!state.alone || least >= safe) break;
            double const other = closest(fvel, svel, side);
            if (other > least + (side == state.bossSide ? 0. : 100.)) least = other, state.bossTurn = side;
        }
        return least;
    };
    state.bossTurn = state.bossSide;
    double best = farthest(command.fvel, command.svel);
    // With a closed door in between there is no need to allow for a surprise.
    if (apart && !cansee(s.x, s.y, s.z - (32 << 8), s.sectnum, p.pos.x, p.pos.y, p.pos.z, p.cursectnum)) safe = 1450.;
    if (best < safe)
    {
        double const start = best;
        int chosen = -1, turn = state.bossTurn;
        for (int angle = 0; angle < 2048; angle += 128)
        {
            int const x = sintable[(angle + 512) & 2047], y = sintable[angle], longest = std::max({ std::abs(x), std::abs(y), 1 });
            state.bossTurn = state.bossSide;
            double const least = farthest(double(x) / longest * BotRunInput, double(y) / longest * BotRunInput);
            if (least > best) best = least, chosen = angle, turn = state.bossTurn;
        }
        if (chosen >= 0 && best > start + 50.)
        {
            state.bossSide = turn;
            int const x = sintable[(chosen + 512) & 2047], y = sintable[chosen], longest = std::max({ std::abs(x), std::abs(y), 1 });
            command.fvel = int(double(x) / longest * BotRunInput);
            command.svel = int(double(y) / longest * BotRunInput);
        }
    }
    body.cstat = cstat;
    sprite[boss].cstat = solid;
}

// A solid block which turns crushes whoever leans against it. Go round it
// without touching.
void shunGears(DukePlayer_t const& p, input_t& command)
{
    constexpr int Horizon = 8, Margin = 212; // Ticks, and the width of the player with some space.
    if (sprite[p.i].extra <= 0 || !validSector(p.cursectnum) || (!command.fvel && !command.svel)
        || int64_t(getflorzofslope(p.cursectnum, p.pos.x, p.pos.y)) - p.truefz > p.autostep) return; // Not on a bridge.
    for (int i = headspritestat[STAT_EFFECTOR]; i >= 0; i = nextspritestat[i])
    {
        auto const& s = sprite[i];
        if (s.lotag != SE_0_ROTATING_SECTOR || !validSector(s.sectnum) || s.sectnum == p.cursectnum || !E_SpriteIsValid(s.owner)
            || sector[s.sectnum].lotag == ST_30_ROTATE_RISE_BRIDGE || actor[s.owner].t_data[0] != 1) continue;
        auto const& block = sector[s.sectnum];
        auto const& pivot = sprite[s.owner];
        if (inside(pivot.x, pivot.y, s.sectnum) != 1 || distance(pivot.xyz, p.pos) > 6000.) continue;
        // Can the player walk onto it, or below?
        if (block.floorz >= p.truefz - p.autostep && block.ceilingz < p.pos.z) continue;
        double reach = 0.;
        for (int w = block.wallptr; w < block.wallptr + block.wallnum; ++w)
            reach = std::max(reach, std::hypot(double(wall[w].x) - pivot.x, double(wall[w].y) - pivot.y));
        auto const closest = [&](double fvel, double svel) {
            double x = p.pos.x, y = p.pos.y, vx = p.vel.x / 16384., vy = p.vel.y / 16384., least = Unreachable;
            int16_t room = p.cursectnum;
            for (int tick = 0; tick < Horizon; ++tick)
            {
                vx = (vx + fvel * 64. * TICSPERFRAME / 16384.) * p.runspeed / 65536.;
                vy = (vy + svel * 64. * TICSPERFRAME / 16384.) * p.runspeed / 65536.;
                least = std::min(least, std::hypot((x += vx) - pivot.x, (y += vy) - pivot.y));
                updatesector(int(x), int(y), &room);
                if (room < 0) break; // Into a wall.
                if (room != s.sectnum && int64_t(getflorzofslope(room, int(x), int(y))) - p.truefz > LongDrop) return -Unreachable;
            }
            return least - reach;
        };
        if (closest(command.fvel, command.svel) >= Margin) continue;
        int const wanted = getangle(command.fvel, command.svel);
        double best = -Unreachable;
        int chosen = -1;
        for (int turn = 0; turn < 2048; turn += 64)
        {
            int const angle = turn & 64 ? (wanted + (turn + 64) / 2) & 2047 : (wanted - turn / 2) & 2047;
            int const x = sintable[(angle + 512) & 2047], y = sintable[angle], longest = std::max({ std::abs(x), std::abs(y), 1 });
            // Far enough is good enough. Then the first one is closest to the way it wants to go.
            double const least = std::min<double>(Margin, closest(double(x) / longest * BotRunInput, double(y) / longest * BotRunInput));
            if (least > best + 1.) best = least, chosen = angle;
        }
        if (chosen < 0) return;
        int const x = sintable[(chosen + 512) & 2047], y = sintable[chosen], longest = std::max({ std::abs(x), std::abs(y), 1 });
        command.fvel = int(double(x) / longest * BotRunInput);
        command.svel = int(double(y) / longest * BotRunInput);
        return;
    }
}

// Enemies with guns shoot where they face, and turn towards a player by a quarter
// of the way in each tick. Their shots pass behind someone running across, as
// long as he doesn't slow down. Sentry drones are slower than a running player, and
// can't turn during a charge. Look ahead for the run which costs the least.
bool outrunAim(DukePlayer_t const& p, SlotState& state, Plan const& plan, input_t& command)
{
    constexpr int Gunfire = 20, Charge = 28;
    constexpr double Push = 40., Friction = .8118, Spread = 32., HalfWidth = 170., Fuse = 1596., Blast = 2048.;
    // The bullets of a battlelord always go towards the player. Next to him he does
    // nothing but fire. From farther away he prefers his mortar.
    constexpr double LordRange = 2548., LordSpread = 64.;
    struct Gunner { vec3_t pos; int ang; int16_t sectorNum; double weight; bool lord = false; };
    std::vector<Gunner> gunners;
    struct Drone { double x, y; int z, ang; double speed; bool charging; int16_t sectorNum; vec3_t from; };
    std::vector<Drone> drones;
    for (int status : { STAT_ACTOR, STAT_ZOMBIEACTOR, STAT_STANDABLE })
        for (int i = headspritestat[status]; i >= 0; i = nextspritestat[i])
        {
            auto const& s = sprite[i];
            if (s.picnum == TRIPBOMB && distance(s.xyz, p.pos) < 4000.) return false;
            if (s.picnum == DRONE && s.pal != 1 && aliveEnemy(i) && validSector(s.sectnum) && distance(s.xyz, p.pos) < 6000. && drones.size() < 6
                && visible(p.pos, p.cursectnum, spriteCenter(i), s.sectnum))
                drones.push_back({ double(s.x), double(s.y), s.z, s.ang & 2047, std::abs(s.xvel) / 2., s.xvel > 150, s.sectnum, s.xyz });
            bool const enforcer = s.picnum == LIZMAN || s.picnum == LIZMANSTAYPUT || s.picnum == LIZMANSPITTING || s.picnum == LIZMANJUMP;
            bool const pig = s.picnum == PIGCOP || s.picnum == PIGCOPSTAYPUT || s.picnum == PIGCOPDIVE;
            bool const trooper = s.picnum >= LIZTROOP && s.picnum < LIZTROOP + 72;
            bool const lord = state.alone && s.pal && (s.picnum == BOSS1 || s.picnum == BOSS1STAYPUT) && !shrunkEnemy(s);
            if ((!enforcer && !pig && !trooper && !lord) || s.xrepeat < 24 || s.pal == 1 || !aliveEnemy(i) || !validSector(s.sectnum)) continue;
            if (distance(s.xyz, p.pos) > 9000. || !visible(p.pos, p.cursectnum, spriteCenter(i), s.sectnum)) continue;
            if (lord) gunners.push_back({ spriteCenter(i), s.ang & 2047, s.sectnum, raisedGun(i) ? 3.5 : .5, true });
            else gunners.push_back({ s.xyz, s.ang & 2047, s.sectnum, enforcer ? 1.25 : pig ? 1. : .4 });
        }
    if (gunners.empty() && drones.empty()) return false;
    int const Ahead = drones.empty() ? Gunfire : Charge;
    std::sort(gunners.begin(), gunners.end(), [&](Gunner const& a, Gunner const& b) {
        return distance(a.pos, p.pos) - 4000. * a.lord < distance(b.pos, p.pos) - 4000. * b.lord; });
    if (gunners.size() > 4) gunners.resize(4);

    bool const aiming = E_SpriteIsValid(plan.targetId) && aliveEnemy(plan.targetId);
    vec3_t const target = aiming ? spriteCenter(plan.targetId) : p.pos;
    double nearest = 1100., farthest = 3200.;
    if (plan.weaponKind == PISTOL_WEAPON__STATIC || plan.weaponKind == CHAINGUN_WEAPON__STATIC) nearest = 1500., farthest = 4500.;
    if (explosiveSpeed(plan.weaponKind)) nearest = projectileSplashRadius(plan.weaponKind, g_rpgRadius) + 900., farthest = 6000.;
    auto& body = sprite[p.i];
    auto const cstat = body.cstat;
    body.cstat = 0;
    // Runs either in one direction, or in a circle around the closest one.
    struct Run { double x, y; int angle; };
    auto const thrust = [&](vec3_t const& from, int angle, bool circle) {
        vec3_t const& centre = gunners.empty() ? drones[0].from : gunners[0].pos;
        if (circle) angle += getangle(centre.x - from.x, centre.y - from.y);
        double const x = sintable[(angle + 512) & 2047] / 16384., y = sintable[angle & 2047] / 16384., longest = std::max(std::abs(x), std::abs(y));
        return Run{ x / longest, y / longest, angle & 2047 };
    };
    auto const cost = [&](int angle, bool circle) {
        vec3_t spot = p.pos;
        int16_t sectorNum = p.cursectnum;
        double vx = p.vel.x / 16384., vy = p.vel.y / 16384., total = 0., weight = 1.;
        std::array<int, 4> facing{};
        std::array<bool, 4> hidden{};
        for (size_t i = 0; i < gunners.size(); ++i) facing[i] = gunners[i].ang;
        auto chasers = drones;
        int const footing = p.truefz;
        for (int t = 1; t <= Ahead; ++t, weight *= .95)
        {
            auto const run = angle < 0 ? Run{ 0., 0., 0 } : thrust(spot, angle, circle);
            vx = (vx + run.x * Push) * Friction;
            vy = (vy + run.y * Push) * Friction;
            clipmove(&spot, &sectorNum, int32_t(vx * 16384.), int32_t(vy * 16384.), 164, 4 << 8, p.autostep, CLIPMASK0);
            if (!validSector(sectorNum)) return 1000.;
            int const pic = sector[sectorNum].floorpicnum;
            if (sectorNum != p.cursectnum && (pic == HURTRAIL || pic == FLOORSLIME || pic == FLOORPLASMA
                || int64_t(getflorzofslope(sectorNum, spot.x, spot.y)) - footing > LongDrop
                || (size_t(sectorNum) < hazardRegions.size() && hazardRegions[sectorNum] == HazardRegion::Inside)))
                return total + 60. * weight;
            bool const look = t % 4 == 0;
            for (auto& drone : chasers)
            {
                if (drone.speed < 0.) continue;
                if (!drone.charging)
                {
                    drone.ang = (drone.ang + (angleDifference(drone.ang, getangle(spot.x - int(drone.x), spot.y - int(drone.y))) >> 4)) & 2047;
                    drone.speed = std::max(drone.speed, 64.);
                }
                drone.x += drone.speed * sintable[(drone.ang + 512) & 2047] / 16384.;
                drone.y += drone.speed * sintable[drone.ang] / 16384.;
                double const gap = std::hypot(std::hypot(drone.x - spot.x, drone.y - spot.y), (double(drone.z) - spot.z) / 16.);
                if (gap < Fuse)
                {
                    // It goes off once, and does the more harm the closer it is.
                    total += (6. + 5. * (Fuse - gap) / Fuse) * weight;
                    drone.speed = -1.;
                }
                else if (t == Ahead && gap < Blast + 600.) total += 2.5 * (Blast + 600. - gap) / (Blast + 600. - Fuse) * weight;
            }
            for (size_t i = 0; i < gunners.size() && t <= Gunfire; ++i)
            {
                auto const& gunner = gunners[i];
                double const range = std::max(200., distance(gunner.pos, spot));
                int const towards = getangle(spot.x - gunner.pos.x, spot.y - gunner.pos.y);
                if (gunner.lord)
                {
                    if (look) hidden[i] = !visible(spot, sectorNum, gunner.pos, gunner.sectorNum);
                    if (hidden[i]) continue;
                    bool const near = std::abs(double(spot.x) - gunner.pos.x) + std::abs(double(spot.y) - gunner.pos.y) < LordRange + 200.;
                    total += std::min(1., HalfWidth / range * 1024. / 3.14159 / LordSpread) * (near ? 3.5 : gunner.weight) * weight;
                    if (range < 700.) total += (700. - range) / 700. * weight;
                    continue;
                }
                int const lag = angleDifference(facing[i], towards);
                // How much of the cone of fire does the body fill?
                double const half = HalfWidth / range * 1024. / 3.14159;
                double const hit = std::max(0., std::min(lag + Spread, half) - std::max(lag - Spread, -half)) / (2. * Spread);
                total += hit * gunner.weight * weight;
                int step = lag >> 2;
                if (step > -8 && step < 0) step = 0;
                facing[i] = (facing[i] + step) & 2047;
                if (range < 700.) total += (700. - range) / 700. * weight;
            }
            if (look && aiming && !visible(spot, sectorNum, target, sprite[plan.targetId].sectnum)) total += 1.2 * weight;
        }
        if (aiming)
        {
            double const range = distance(spot, target);
            total += std::max({ 0., nearest - range, range - farthest }) / 700.;
        }
        return total;
    };
    bool const steady = currentTick - state.strafe.tick <= 3 && state.strafe.angle >= 0;
    double best = cost(-1, false);
    int angle = -1;
    auto const consider = [&](int candidate, bool circle) {
        double total = cost(candidate, circle);
        int const first = thrust(p.pos, candidate, circle).angle;
        if (steady) total += std::abs(angleDifference(first, state.strafe.angle)) / 1024. * .8;
        if (total < best) best = total, angle = first;
    };
    for (int i = 0; i < Directions; ++i) consider(i * 2048 / Directions, false);
    for (int side : { -1, 1 })
        for (int across : { 384, 512, 640 }) consider(side * across & 2047, true);
    body.cstat = cstat;
    state.strafe.angle = angle;
    state.strafe.tick = currentTick;
    if (angle < 0)
    {
        command.fvel = p.fric.x;
        command.svel = p.fric.y;
        return true;
    }
    auto const run = thrust(p.pos, angle, false);
    command.fvel = int(run.x * BotRunInput) + p.fric.x;
    command.svel = int(run.y * BotRunInput) + p.fric.y;
    return true;
}

// Does something which flies past touch a square around the player on its way?
bool touchesOnItsWay(double x, double y, double dx, double dy, double half)
{
    double enter = 0., leave = 1.;
    for (auto const& axis : { std::make_pair(x, dx), std::make_pair(y, dy) })
    {
        if (std::abs(axis.second) < .01)
        {
            if (std::abs(axis.first) >= half) return false;
            continue;
        }
        double const a = (-half - axis.first) / axis.second, b = (half - axis.first) / axis.second;
        enter = std::max(enter, std::min(a, b));
        leave = std::min(leave, std::max(a, b));
    }
    return enter < leave;
}

// Rockets take a while to arrive. Run to where the blast does the least harm,
// which may also be behind a corner. The balls of an octabrain only hurt those
// whom they touch, so a few steps aside are enough.
// The mortar shells of a battlelord fly in an arc, and go off next to a player.
bool dodgeBlasts(DukePlayer_t const& p, int slot, Plan const& plan, input_t& command)
{
    constexpr double Flight = 12000., TopSpeed = 165., Shortest = 60., Fuse = 900.;
    // Players collide with projectiles as squares of 264 units to each side.
    constexpr double Contact = 300.;
    constexpr int MaxTicks = 34;
    struct Rocket { double x, y, z, dx, dy, dz; vec3_t blast; int16_t sectorNum; int ticks; bool own; double radius, strength; bool ball; std::vector<vec3_t> arc; };
    std::vector<Rocket> rockets;
    auto& body = sprite[p.i];
    for (int i = headspritestat[STAT_PROJECTILE]; i >= 0; i = nextspritestat[i])
    {
        auto const& shot = sprite[i];
        bool const ball = shot.picnum == COOLEXPLOSION1;
        if ((shot.picnum != RPG && !ball) || shot.xvel <= 0 || !validSector(shot.sectnum) || distance(shot.xyz, p.pos) > Flight) continue;
        // Don't run after a rocket of one's own either.
        bool const own = shot.owner == p.i;
        if (!own && unsigned(shot.owner) < MAXSPRITES && sprite[shot.owner].picnum == APLAYER && !rules::damageAllowed(slot, P_Get(shot.owner))) continue;
        double const flat = shot.xvel / 2.;
        Rocket rocket{ double(shot.x), double(shot.y), double(shot.z), flat * sintable[(shot.ang + 512) & 2047] / 16384.,
            flat * sintable[shot.ang & 2047] / 16384., shot.zvel / 2., shot.xyz, shot.sectnum, 0, own,
            double(shot.xrepeat < 10 ? g_rpgRadius >> 1 : g_rpgRadius), 1., ball, {} };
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
        // Only the moment when it flies past matters.
        if (ball) rocket.ticks = std::min(rocket.ticks, int(distance(shot.xyz, p.pos) / flat) + 4);
        if (own && shot.xrepeat >= 10 && E_SpriteIsValid(hit.sprite) && enemySprite(sprite[hit.sprite])) rocket.strength = 2.2;
        rockets.push_back(rocket);
    }
    for (int i = headspritestat[STAT_ACTOR]; i >= 0; i = nextspritestat[i])
    {
        auto const& shell = sprite[i];
        if (shell.picnum != MORTER || shell.xvel <= 0 || actor[i].t_data[3] || !validSector(shell.sectnum) || distance(shell.xyz, p.pos) > Flight
            || unsigned(shell.owner) >= MAXSPRITES || !enemySprite(sprite[shell.owner])) continue;
        Rocket rocket{ double(shell.x), double(shell.y), double(shell.z), 0., 0., 0., shell.xyz, shell.sectnum, MaxTicks + 1, false,
            double(g_morterRadius), .5, false, { shell.xyz } };
        vec3_t pos = shell.xyz;
        int16_t sectorNum = shell.sectnum;
        int speed = shell.xvel, climb = shell.zvel, bounces = shell.yvel;
        for (int t = 1; t <= MaxTicks; ++t)
        {
            int const floor = getflorzofslope(sectorNum, pos.x, pos.y) - ZOFFSET, ceiling = getceilzofslope(sectorNum, pos.x, pos.y);
            if (pos.z < floor) climb += sector[sectorNum].lotag == ST_2_UNDERWATER ? g_spriteGravity / 6 : g_spriteGravity;
            else
            {
                pos.z = floor;
                climb = bounces < 3 ? -((4 - bounces++) << 8) : 0;
            }
            if (pos.z < ceiling) pos.z = ceiling + (3 << 8), climb = 0;
            vec3_t const next{ pos.x + mulscale14(speed, sintable[(shell.ang + 512) & 2047]), pos.y + mulscale14(speed, sintable[shell.ang & 2047]), pos.z + climb };
            int16_t nextSector = sectorNum;
            updatesector(next.x, next.y, &nextSector);
            if (nextSector < 0 || !cansee(pos.x, pos.y, pos.z, sectorNum, next.x, next.y, std::min(next.z, int(getflorzofslope(nextSector, next.x, next.y)) - 256), nextSector))
            {
                rocket.ticks = t;
                break;
            }
            pos = next;
            sectorNum = nextSector;
            rocket.arc.push_back(pos);
            speed = std::max(0, speed - 5);
        }
        rocket.blast = pos;
        rocket.sectorNum = sectorNum;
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
            for (size_t t = 1; t < rocket.arc.size() && !contact; ++t)
            {
                double bx = path[t].x, by = path[t].y;
                double const run = std::hypot(bx, by);
                if (share < 1. && run > limit) bx *= limit / std::max(1., run), by *= limit / std::max(1., run);
                double const away = std::abs(rocket.arc[t].x - p.pos.x - bx) + std::abs(rocket.arc[t].y - p.pos.y - by)
                    + std::abs(double(rocket.arc[t].z) - p.pos.z) / 16.;
                contact = away < Fuse;
                if (contact) total += 45. - .01 * away;
            }
            if (contact) continue;
            // A near miss is one step away from a hit. Keep clear of it while there is time.
            double close = 0.;
            for (int t = 1; t <= std::min(rocket.ticks, MaxTicks) && !contact && !rocket.own && rocket.arc.empty(); ++t)
            {
                double bx = path[t].x, by = path[t].y;
                double const run = std::hypot(bx, by);
                if (share < 1. && run > limit) bx *= limit / std::max(1., run), by *= limit / std::max(1., run);
                double const offX = rocket.x + rocket.dx * (t - 1) - p.pos.x - bx, offY = rocket.y + rocket.dy * (t - 1) - p.pos.y - by;
                if (std::abs(rocket.z + rocket.dz * t - p.pos.z - (8 << 8)) >= (40 << 8)) continue;
                contact = touchesOnItsWay(offX, offY, rocket.dx, rocket.dy, Contact);
                for (int step : { 1, 2 })
                    if (!contact && touchesOnItsWay(offX, offY, rocket.dx, rocket.dy, Contact + 130. * step)) close = std::max(close, .4 - .13 * step);
            }
            if (!contact) total += (rocket.ball ? 45. : 150.) * close;
            if (contact)
            {
                total += rocket.ball ? 45. : 150.;
                continue;
            }
            if (rocket.ticks > MaxTicks || rocket.ball) continue;
            double const range = std::hypot(distance(rocket.blast, end), (double(rocket.blast.z) - end.z) / 16.);
            if (range < rocket.radius + 150. && (visible(end, endSector, rocket.blast, rocket.sectorNum)
                    || visible({ end.x, end.y, end.z + (24 << 8) }, endSector, rocket.blast, rocket.sectorNum)))
                total += (10. + 90. * (1. - range / (rocket.radius + 150.))) * rocket.strength;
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
    // The boss of a level is more dangerous than anything it fires.
    constexpr double BossReach = 2600.;
    int boss = -1;
    for (int i = headspritestat[STAT_ACTOR]; i >= 0 && boss < 0; i = nextspritestat[i])
        if (bossTile(sprite[i].picnum) && (!sprite[i].pal || sprite[i].picnum == BOSS4) && sprite[i].extra > 0
            && distance(sprite[i].xyz, p.pos) < 3. * BossReach) boss = i;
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
        if (boss >= 0)
        {
            double const gap = distance(end, sprite[boss].xyz);
            if (gap < BossReach && gap < distance(p.pos, sprite[boss].xyz)) cost += 30. + 120. * (1. - gap / BossReach);
        }
        if (cost < best) best = cost, angle = candidate;
    }
    if (angle == -1) return false;
    dodge.angle = angle;
    // With no danger left where the plan leads, there is no reason to go on.
    if (planned > 0.) dodge.until = currentTick + 3;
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
void windUpInCover(DukePlayer_t const& p, SlotState& state, input_t& command)
{
    constexpr int Launch = 11, Aiming = 3; // Ticks
    constexpr double Blast = 600.;
    auto const& duel = state.duel;
    if (!duel.active || !duel.hidden || !duel.stepOut || !E_SpriteIsValid(duel.foe) || !aliveEnemy(duel.foe)
        || p.curr_weapon != SHRINKER_WEAPON || p.weapon_pos || p.ammo_amount[SHRINKER_WEAPON] <= 0) return;
    auto const& foe = sprite[duel.foe];
    auto const at = spriteCenter(duel.foe);
    if (visible(p.pos, p.cursectnum, at, foe.sectnum)) return;
    vec3_t spot = p.pos;
    double vx = velocity(p).x, vy = velocity(p).y;
    double const ax = 40. * (command.fvel - p.fric.x) / BotRunInput, ay = 40. * (command.svel - p.fric.y) / BotRunInput;
    int exposed = -1;
    int16_t sectorNum = p.cursectnum;
    for (int tick = 1; tick <= Launch && exposed < 0; ++tick)
    {
        vx = (vx + ax) * .8123;
        vy = (vy + ay) * .8123;
        // A door frame which is in the way holds the player up.
        clipmove(&spot, &sectorNum, int32_t(vx * 16384.), int32_t(vy * 16384.), 164, 4 << 8, p.autostep, CLIPMASK0);
        if (sectorNum < 0) return;
        if (visible(spot, sectorNum, at, foe.sectnum)) exposed = tick;
    }
    if (exposed < 0) return;
    if (!p.kickback_pic && state.alone)
    {
        // Is there any use in it, over there? If not, take something else.
        int16_t end = sectorNum;
        for (int tick = 0; tick < Aiming && end >= 0; ++tick)
            clipmove(&spot, &end, int32_t(vx * 16384.), int32_t(vy * 16384.), 164, 4 << 8, p.autostep, CLIPMASK0);
        if (crystalMiss(p, spot, duel.foe, exposed + Aiming) >= Blast)
        {
            state.noBoltUntil = currentTick + 4 * TickRate;
            state.noBoltTarget = duel.foe;
            return;
        }
    }
    if (!p.kickback_pic) command.bits |= BIT(SK_FIRE);
    // Too early. The shot has to wait until there is something to see.
    if (p.kickback_pic + exposed < Launch - Aiming)
    {
        command.fvel = p.fric.x;
        command.svel = p.fric.y;
    }
}

// Coming around a corner, over a ledge or through a window, the first bullets
// arrive long before the shrinker goes off. If a battlelord is known to be there,
// pull the trigger a moment before it comes into view.
void windUpAhead(DukePlayer_t const& p, SlotState& state, Plan const& plan, input_t& command)
{
    constexpr int Launch = 11; // Ticks
    constexpr double Blast = 600., Reach = 5000.;
    bool const underway = p.curr_weapon == SHRINKER_WEAPON && p.kickback_pic > 0;
    if (!underway) state.windUp = -1;
    if (p.curr_weapon != SHRINKER_WEAPON || p.weapon_pos || state.duel.active || plan.leaving || sprite[p.i].yrepeat < 32 || !validSector(p.cursectnum)
        || sector[p.cursectnum].lotag == ST_2_UNDERWATER || p.access_incs || p.knee_incs || p.fist_incs || (underway && state.windUp < 0)
        || (!underway && (p.ammo_amount[SHRINKER_WEAPON] <= 0 || (command.bits & BIT(SK_FIRE)) || int32_t(state.windUpRest - currentTick) > 0))) return;
    // Where does this lead within the next moments?
    std::array<std::pair<vec3_t, int16_t>, Launch + 3> path{};
    int steps = 0;
    {
        vec3_t pos = p.pos;
        int16_t sectorNum = p.cursectnum;
        double x = p.vel.x, y = p.vel.y;
        int const eyes = p.on_ground ? footing(p, p.pos, p.cursectnum) - p.pos.z : 40 << 8;
        bool const up = command.bits & BIT(SK_JUMP), down = command.bits & BIT(SK_CROUCH);
        int64_t rise = p.on_ground ? 0 : p.vel.z;
        int jump = p.jumping_counter, jet = p.jetpack_on;
        bool grounded = p.on_ground && !jet;
        if (grounded && up && !p.jumping_toggle) jump = 1, grounded = false;
        auto& body = sprite[p.i];
        auto const cstat = body.cstat;
        body.cstat = 0;
        for (; steps < int(path.size()); ++steps)
        {
            x = (x + command.fvel * 256.) * p.runspeed / 65536.;
            y = (y + command.svel * 256.) * p.runspeed / 65536.;
            clipmove(&pos, &sectorNum, int(x), int(y), 164, 4 << 8, p.autostep, CLIPMASK0);
            if (!validSector(sectorNum)) break;
            int const floor = footing(p, pos, sectorNum), ceiling = getceilzofslope(sectorNum, pos.x, pos.y);
            if (jet)
            {
                // It takes a moment to get going.
                if (jet < 11) pos.z -= ++jet << 7;
                pos.z += (down - up) * 2048;
                pos.z = clamp(pos.z, ceiling + (18 << 8), std::max(floor - (32 << 8), ceiling + (18 << 8)));
            }
            else if (grounded && floor - eyes - pos.z < (24 << 8)) pos.z = floor - eyes;
            else
            {
                grounded = false;
                if (jump && jump < 768)
                {
                    rise -= sintable[(2048 - 128 + jump) & 2047] / 12;
                    jump += 180;
                }
                else rise = std::min<int64_t>((jump ? 0 : rise) + g_spriteGravity + 80, 4096 + 2048), jump = 0;
                pos.z += int(rise);
                if (pos.z < ceiling + (4 << 8)) pos.z = ceiling + (4 << 8), rise = 128, jump = 0;
                if (pos.z >= floor - eyes) pos.z = floor - eyes, grounded = true, rise = 0;
            }
            path[steps] = { pos, sectorNum };
        }
        body.cstat = cstat;
    }
    if (!steps) return;
    auto const shown = [&](int lord) { return visible(p.pos, p.cursectnum, spriteCenter(lord), sprite[lord].sectnum); };
    // Would it get there from where the player will be when it leaves?
    auto const hits = [&](int lord, int ticks) { return ticks > 0 && ticks <= steps && crystalMiss(p, path[ticks - 1].first, lord, ticks) < Blast; };
    int foe = state.windUp;
    if (underway)
    {
        if (!E_SpriteIsValid(foe) || !smallLord(foe) || !validSector(sprite[foe].sectnum)) return;
        if (p.kickback_pic >= Launch && !shown(foe)) state.windUpRest = currentTick + 3 * TickRate;
    }
    else
    {
        foe = -1;
        double nearest = Reach;
        for (int const lord : state.metLords)
        {
            if (!E_SpriteIsValid(lord) || !smallLord(lord) || !aliveEnemy(lord) || untouchable(lord) || !validSector(sprite[lord].sectnum)) continue;
            double const range = distance(p.pos, sprite[lord].xyz);
            if (range >= Reach) continue;
            if (shown(lord)) return;
            if (range >= nearest || !hits(lord, Launch)) continue;
            nearest = range;
            foe = lord;
        }
        if (foe < 0) return;
        state.windUp = foe;
        command.bits |= BIT(SK_FIRE);
    }
    vec3_t aim = sprite[foe].xyz;
    aim.z -= 16 << 8;
    int const turn = angleDifference(fix16_to_int(p.q16ang), getangle(aim.x - p.pos.x, aim.y - p.pos.y));
    int const pitch = aimHorizon(p, aim, SHRINKER_WEAPON) - fix16_to_int(p.q16horiz) - fix16_to_int(p.q16horizoff);
    command.q16avel = fix16_from_int(clamp(turn, -112, 112));
    command.q16horz = fix16_from_int(clamp(pitch, -24, 24));
    if (shown(foe))
    {
        saveCrystal(p, foe, command);
        return;
    }
    // Too early? Then the shot has to wait until there is something to see.
    int const left = Launch - p.kickback_pic;
    if (p.on_ground && !plan.jump && left > 0 && !hits(foe, left) && (hits(foe, left + 1) || hits(foe, left + 3)))
    {
        command.fvel = p.fric.x;
        command.svel = p.fric.y;
    }
}

// Fire at the edge of a battlelord which can't hit back.
bool snipe(DukePlayer_t const& p, SlotState& state, Plan const& plan, input_t& command)
{
    auto& duel = state.duel;
    int const lotag = sector[p.cursectnum].lotag;
    if (!duel.sniping || !state.alone || !E_SpriteIsValid(duel.foe) || !aliveEnemy(duel.foe) || untouchable(duel.foe) || shrunkEnemy(sprite[duel.foe]) || sprite[p.i].xrepeat < 32
        || !p.on_ground || p.jetpack_on || lotag == ST_1_ABOVE_WATER || lotag == ST_2_UNDERWATER || plan.leaving || plan.jump || plan.jumpTo >= 0
        || plan.takeFall || plan.crossing >= 0 || plan.dashTo >= 0 || plan.mineEscape >= 0 || distance(p.pos, duel.stand) > 3000.) return false;
    int const kind = p.curr_weapon;
    Threat enemy{};
    enemy.pos = spriteCenter(duel.foe);
    enemy.id = duel.foe;
    enemy.sector = sprite[duel.foe].sectnum;
    vec3_t aim = enemy.pos;
    bool const shown = exposedEdge(p.pos, p.cursectnum, enemy, aim) >= 40.;
    if (!shown) aim = enemy.pos;
    // The blast of the ray counts from the feet.
    bool legs = false;
    if (kind == SHRINKER_WEAPON && shown)
    {
        // What sticks out can be in another sector than the rest of it.
        int16_t aimSector = int16_t(enemy.sector);
        updatesector(aim.x, aim.y, &aimSector);
        for (int up : { 16, 8, 24 })
        {
            aim.z = sprite[duel.foe].z - (up << 8);
            legs = visible(p.pos, p.cursectnum, aim, aimSector);
            if (legs) break;
        }
    }
    runTo(p, duel.stand, 0., command);
    if (kind == SHRINKER_WEAPON && shown && !p.kickback_pic)
    {
        constexpr int Launch = 12;
        legs = legs && crystalMiss(p, duel.foe, Launch, command) < 600.;
        if (!legs && distance(p.pos, duel.stand) < 100.) duel.legsHidden = currentTick + 10 * TickRate;
    }
    int const turn = angleDifference(fix16_to_int(p.q16ang), getangle(aim.x - p.pos.x, aim.y - p.pos.y));
    int const pitch = aimHorizon(p, aim, kind) - fix16_to_int(p.q16horiz) - fix16_to_int(p.q16horizoff);
    command.q16avel = fix16_from_int(clamp(turn, -112, 112));
    command.q16horz = fix16_from_int(clamp(pitch, -24, 24));
    command.bits &= ~(BIT(SK_FIRE) | BIT(SK_JUMP));
    bool const gun = kind == SHOTGUN_WEAPON || kind == CHAINGUN_WEAPON || kind == PISTOL_WEAPON
        || (kind == SHRINKER_WEAPON && !p.kickback_pic && !rayUnderway(p, duel.foe) && legs);
    if (shown && gun && std::abs(turn) <= 112 + 8 && std::abs(pitch) <= 24 + 6 && !p.weapon_pos && p.ammo_amount[kind] > 0) command.bits |= BIT(SK_FIRE);
    return true;
}

// Without a crystal, show up in front of a small battlelord only for as long as
// it takes to fire, and be gone again before its first bullets arrive. Every
// tick counts, so this can't wait for the next plan.
void strikeFromCover(DukePlayer_t const& p, SlotState& state, Plan const& plan, input_t& command)
{
    constexpr double Sight = 6500.;
    constexpr int Launch = 4; // Ticks between pulling the trigger and the shot
    int const Guns[] = { PISTOL_WEAPON, SHOTGUN_WEAPON, CHAINGUN_WEAPON, RPG_WEAPON, DEVISTATOR_WEAPON };
    auto& strike = state.strike;
    int const lotag = sector[p.cursectnum].lotag;
    if (!state.alone || !p.on_ground || p.jetpack_on || sprite[p.i].xrepeat < 32 || lotag == ST_1_ABOVE_WATER || lotag == ST_2_UNDERWATER
        || plan.leaving || plan.jump || plan.jumpTo >= 0 || plan.takeFall || plan.crossing >= 0 || plan.dashTo >= 0 || plan.mineEscape >= 0 || plan.fleeing)
    {
        strike.hidden.clear();
        strike.seenAt = 0;
        return;
    }
    // Bullets hit whatever sticks out, even if the eyes don't see the gun.
    auto const exposedTo = [](int i, vec3_t const& pos, int sectorNum) {
        Threat enemy{};
        enemy.pos = spriteCenter(i), enemy.id = i, enemy.sector = sprite[i].sectnum;
        return visible(pos, sectorNum, enemy.pos, enemy.sector) || inLineOfFire(pos, sectorNum, enemy);
    };
    int foe = -1;
    double range = Sight;
    for (int status : { STAT_ACTOR, STAT_ZOMBIEACTOR })
        for (int i = headspritestat[status]; i >= 0; i = nextspritestat[i])
        {
            if (!smallLord(i) || !aliveEnemy(i) || untouchable(i) || !validSector(sprite[i].sectnum)) continue;
            double const away = distance(p.pos, spriteCenter(i));
            if (away >= range || !exposedTo(i, p.pos, p.cursectnum)) continue;
            range = away;
            foe = i;
        }
    auto const run = [&](vec3_t const& to) {
        double const x = double(to.x) - p.pos.x, y = double(to.y) - p.pos.y, longest = std::max({ 1., std::abs(x), std::abs(y) });
        command.fvel = int(x / longest * BotRunInput) + p.fric.x;
        command.svel = int(y / longest * BotRunInput) + p.fric.y;
        command.bits &= ~BIT(SK_JUMP);
    };
    // It moves as well. Take the last place which is still out of its sight, or
    // whatever else is close.
    auto const goBack = [&](int from) {
        for (auto step = strike.hidden.rbegin(); step != strike.hidden.rend(); ++step)
            if (!exposedTo(from, step->pos, step->sector))
            {
                run(step->pos);
                return true;
            }
        constexpr int Directions = 16;
        for (int length : { 300, 600, 1000, 1500 })
            for (int i = 0; i < Directions; ++i)
            {
                int const angle = i * 2048 / Directions;
                vec3_t spot{ p.pos.x + mulscale14(length, sintable[(angle + 512) & 2047]), p.pos.y + mulscale14(length, sintable[angle]), p.pos.z };
                int16_t sectorNum = p.cursectnum;
                if (!walkTo(p, p.pos, p.cursectnum, spot, sectorNum, false) || !validSector(sectorNum) || exposedTo(from, spot, sectorNum)) continue;
                run(spot);
                return true;
            }
        return false;
    };
    // Up close it never stops firing. Get out of its sight, or at least away from
    // it, instead of standing there. But don't let it bar the way forever.
    auto const evade = [&](int from) {
        constexpr double Restless = 2700.;
        auto& flight = state.evasion;
        auto const at = spriteCenter(from);
        if (range > Restless || sprite[from].extra > 1000 || int32_t(flight.restUntil - currentTick) > 0) return;
        if (++flight.spent > 10 * int(TickRate))
        {
            flight.spent = 0;
            flight.restUntil = currentTick + 8 * TickRate;
            return;
        }
        auto const choose = [&](vec3_t const& spot, int16_t sectorNum, unsigned ticks) {
            flight.way.clear();
            flight.spot = spot;
            flight.sector = sectorNum;
            flight.foe = from;
            flight.until = currentTick + ticks;
            run(spot);
        };
        // Cut the corners as far as possible.
        auto const follow = [&] {
            for (size_t n = flight.way.size(); n-- > 0;)
            {
                vec3_t spot = flight.way[n];
                int16_t sectorNum = p.cursectnum;
                if (!walkTo(p, p.pos, p.cursectnum, spot, sectorNum, false)) continue;
                run(spot);
                return true;
            }
            return false;
        };
        if (flight.foe == from && int32_t(flight.until - currentTick) > 0)
        {
            if (flight.way.empty() ? distance(p.pos, flight.spot) > 80. : !exposedTo(from, flight.spot, flight.sector) && follow())
            {
                if (flight.way.empty()) run(flight.spot);
                return;
            }
        }
        double const nearest = std::min(range * .8, 1000.);
        auto const past = [&](vec3_t const& to) {
            double const x = double(to.x) - p.pos.x, y = double(to.y) - p.pos.y, u = double(at.x) - p.pos.x, v = double(at.y) - p.pos.y;
            double const part = clamp((x * u + y * v) / std::max(1., x * x + y * y), 0., 1.);
            return std::hypot(u - x * part, v - y * part) < nearest;
        };
        // The nearest place out of its sight, no matter around how many corners.
        auto const sneak = [&](double longest) {
            constexpr int Cell = 160, Most = 500, Side = 41;
            struct Node { vec3_t pos; int16_t sector; int column, row, before, steps; bool hidden; };
            std::vector<Node> nodes{ { p.pos, p.cursectnum, 0, 0, -1, 0, false } };
            std::vector<bool> seen(Side * Side);
            seen[Side / 2 * Side + Side / 2] = true;
            int goal = -1;
            for (size_t n = 0; n < nodes.size() && nodes.size() < size_t(Most); ++n)
            {
                Node const node = nodes[n];
                if (node.steps * Cell >= longest || (goal >= 0 && node.steps > nodes[goal].steps + 1)) break;
                for (int d = 0; d < 4; ++d)
                {
                    int const column = node.column + (d == 0) - (d == 1), row = node.row + (d == 2) - (d == 3);
                    if (std::max(std::abs(column), std::abs(row)) > Side / 2) continue;
                    auto known = seen[(row + Side / 2) * Side + column + Side / 2];
                    if (known) continue;
                    vec3_t spot{ p.pos.x + column * Cell, p.pos.y + row * Cell, node.pos.z };
                    int16_t sectorNum = node.sector;
                    if (std::hypot(double(spot.x) - at.x, double(spot.y) - at.y) < nearest
                        || !walkTo(p, node.pos, node.sector, spot, sectorNum, false) || !validSector(sectorNum)) continue;
                    known = true;
                    bool const hidden = !exposedTo(from, spot, sectorNum);
                    nodes.push_back({ spot, sectorNum, column, row, int(n), node.steps + 1, hidden });
                    // Rather not right at the edge.
                    if (hidden && (goal < 0 || (node.hidden && !nodes[nodes[goal].before].hidden))) goal = int(nodes.size()) - 1;
                }
            }
            if (goal < 0) return false;
            flight.way.clear();
            for (int n = goal; n > 0; n = nodes[n].before) flight.way.push_back(nodes[n].pos);
            std::reverse(flight.way.begin(), flight.way.end());
            flight.spot = nodes[goal].pos;
            flight.sector = nodes[goal].sector;
            flight.foe = from;
            flight.until = currentTick + 2 * TickRate;
            return follow();
        };
        int const away = getangle(p.pos.x - at.x, p.pos.y - at.y);
        vec3_t farthest{};
        int16_t farthestSector = -1;
        double most = range + 200.;
        for (int length : { 300, 600, 1000, 1500, 2200, 3000 })
            for (int turn : { 0, 128, -128, 256, -256, 384, -384, 512, -512, 640, -640, 768, -768, 896, -896 })
            {
                int const angle = (away + turn) & 2047;
                vec3_t spot{ p.pos.x + mulscale14(length, sintable[(angle + 512) & 2047]), p.pos.y + mulscale14(length, sintable[angle]), p.pos.z };
                int16_t sectorNum = p.cursectnum;
                if (length == 1500 && !turn && sneak(3000.)) return;
                if (past(spot) || !walkTo(p, p.pos, p.cursectnum, spot, sectorNum, false) || !validSector(sectorNum)) continue;
                if (!exposedTo(from, spot, sectorNum)) return choose(spot, sectorNum, TickRate);
                if (length < 1000 || distance(spot, at) <= most) continue;
                most = distance(spot, at);
                farthest = spot;
                farthestSector = sectorNum;
            }
        if (farthestSector >= 0) choose(farthest, farthestSector, TickRate / 3);
    };
    int const kind = p.curr_weapon;
    if ((p.gotweapon & BIT(SHRINKER_WEAPON)) && p.ammo_amount[SHRINKER_WEAPON] > 0)
    {
        // One hit from it is worth more than any cover.
        strike.hidden.clear();
        strike.seenAt = 0;
        if (foe < 0 || shrinkingEnemy(foe)) state.steady = 0;
        else if (state.duel.active) {}
        else if (kind != SHRINKER_WEAPON || p.weapon_pos) evade(foe);
        // Something is in the way. That won't change by staying in front of its gun.
        else if (state.heldFire >= 3 && sprite[foe].statnum != STAT_ZOMBIEACTOR) evade(foe);
        else if (plan.targetId == foe && plan.weaponKind == SHRINKER_WEAPON__STATIC && !state.heldFire
                 && (sprite[foe].statnum == STAT_ZOMBIEACTOR || state.wakeShots == 1) && ++state.steady < int(TickRate))
        {
            // Don't walk or fall into its room while the crystals are on their way.
            command.fvel = clamp(-p.vel.x / (64 * TICSPERFRAME), -BotRunInput, BotRunInput);
            command.svel = clamp(-p.vel.y / (64 * TICSPERFRAME), -BotRunInput, BotRunInput);
            command.bits &= ~BIT(SK_JUMP);
        }
        return;
    }
    bool const blast = kind == RPG_WEAPON || kind == DEVISTATOR_WEAPON;
    bool const gun = blast || kind == SHOTGUN_WEAPON || kind == CHAINGUN_WEAPON || kind == PISTOL_WEAPON;
    bool const loaded = gun && !p.weapon_pos && p.ammo_amount[kind] > 0;
    auto const aimAt = [&](int i) {
        auto const at = spriteCenter(i);
        int const turn = angleDifference(fix16_to_int(p.q16ang), getangle(at.x - p.pos.x, at.y - p.pos.y));
        int const pitch = aimHorizon(p, at, kind) - fix16_to_int(p.q16horiz) - fix16_to_int(p.q16horizoff);
        command.q16avel = fix16_from_int(clamp(turn, -112, 112));
        command.q16horz = fix16_from_int(clamp(pitch, -24, 24));
        return std::abs(turn) <= 112 + 16 && std::abs(pitch) <= 24 + 8;
    };
    if (foe < 0)
    {
        if (state.evasion.spent > 0) --state.evasion.spent;
        if (strike.seenAt)
        {
            // Bullets still fly past the corner.
            if (!strike.goneAt) strike.goneAt = currentTick;
            if (currentTick - strike.goneAt < 8 && !strike.hidden.empty() && aliveEnemy(strike.foe))
            {
                // Deeper into cover than the first place without a view.
                if (distance(p.pos, strike.hidden.back().pos) < 200. && strike.hidden.size() > 1) strike.hidden.pop_back();
                run(strike.hidden.back().pos);
                return;
            }
            strike.seenAt = 0;
            strike.hidden.clear();
        }
        strike.hidden.push_back({ p.pos, p.cursectnum, currentTick });
        while (currentTick - strike.hidden.front().tick > 12) strike.hidden.erase(strike.hidden.begin());
        // On the way out. Pellets take a moment to leave the gun.
        auto const& duel = state.duel;
        if (!duel.active || !duel.hidden || !duel.stepOut || !loaded || !E_SpriteIsValid(duel.foe) || !aliveEnemy(duel.foe) || !sprite[duel.foe].pal
            || !bossTile(sprite[duel.foe].picnum)) return;
        auto const& s = sprite[duel.foe];
        auto const at = spriteCenter(duel.foe);
        vec3_t spot = p.pos;
        int16_t sectorNum = p.cursectnum;
        double vx = velocity(p).x, vy = velocity(p).y;
        double const ax = 40. * (command.fvel - p.fric.x) / BotRunInput, ay = 40. * (command.svel - p.fric.y) / BotRunInput;
        for (int tick = 1; tick <= 6; ++tick)
        {
            vx = (vx + ax) * .8123;
            vy = (vy + ay) * .8123;
            clipmove(&spot, &sectorNum, int32_t(vx * 16384.), int32_t(vy * 16384.), 164, 4 << 8, p.autostep, CLIPMASK0);
            if (sectorNum < 0) return;
            if (!visible(spot, sectorNum, at, s.sectnum)) continue;
            if (aimAt(duel.foe) && kind == SHOTGUN_WEAPON && tick < Launch && !p.kickback_pic && distance(spot, at) < 5500.) command.bits |= BIT(SK_FIRE);
            return;
        }
        return;
    }
    if (!strike.seenAt)
    {
        if (strike.hidden.empty() || state.outgunned || currentTick - strike.hidden.back().tick > 3 || int32_t(strike.restUntil - currentTick) > 0)
        {
            // There is nothing to be won without any ammunition.
            if (std::any_of(std::begin(Guns), std::end(Guns), [&](int own) { return (p.gotweapon & BIT(own)) && p.ammo_amount[own] > 0; })) evade(foe);
            return;
        }
        strike.idle = foe == strike.foe && sprite[foe].extra == strike.health ? strike.idle + 1 : 0;
        strike.foe = foe;
        strike.health = sprite[foe].extra;
        if (strike.idle >= 6)
        {
            strike.idle = 0;
            strike.restUntil = currentTick + 20 * TickRate;
            return;
        }
        strike.seenAt = currentTick;
    }
    strike.goneAt = 0;
    uint32_t const shown = currentTick - strike.seenAt;
    if (shown > TickRate || strike.hidden.empty())
    {
        // There is no way back.
        strike.seenAt = 0;
        strike.hidden.clear();
        strike.restUntil = currentTick + 3 * TickRate;
        return;
    }
    if (gun)
    {
        bool const aligned = aimAt(foe);
        auto const at = spriteCenter(foe);
        int const look = getangle(at.x - p.pos.x, at.y - p.pos.y);
        int const splash = blast ? g_rpgRadius : 0;
        command.bits &= ~BIT(SK_FIRE);
        if (loaded && aligned && (kind != SHOTGUN_WEAPON || range < 5500.)
            && (!blast || (range > splash + 700. && launchClear(p, splash) && rocketClearance(p, at, look, splash) && !enemyAhead(p, look, splash)))) command.bits |= BIT(SK_FIRE);
    }
    // Let the shot leave the gun first, unless it fires already.
    bool const patient = loaded && !raisedGun(foe) && (kind == SHOTGUN_WEAPON ? false : blast ? p.kickback_pic < Launch - 1 && shown < 5 : shown < 3);
    if (!patient && !goBack(foe))
    {
        strike.seenAt = 0;
        strike.hidden.clear();
    }
}

// Whoever hunts the player won't stay where they are until the body is back to full
// size, and running into a corner is the end. Which way out leaves the most room at
// that moment? Returns -1 if the way ahead is as good as any.
int outrun(DukePlayer_t const& p, SlotState& state, int ticks, input_t const& command)
{
    // The body is in danger until it is tall enough to look over the floor again.
    int const small = shrunkFor(p), growing = std::max(1, 34 - sprite[p.i].yrepeat);
    int const Step = ticks > 60 ? 10 : 5;
    constexpr int Ways = 16, Prey = 34;
    struct Pursuer { vec3_t pos; double reach; bool alive; double speed; };
    ticks = small + growing;
    std::vector<Pursuer> all;
    for (int status : { STAT_DEFAULT, STAT_ACTOR, STAT_ZOMBIEACTOR, STAT_STANDABLE })
        for (int i = headspritestat[status]; i >= 0; i = nextspritestat[i])
        {
            auto const& s = sprite[i];
            if ((s.cstat & 49) != 1 || !s.xrepeat || !validSector(s.sectnum) || distance(s.xyz, p.pos) > 3500.
                || std::abs(double(s.z) - p.pos.z) > (90 << 8)) continue;
            auto const pace = std::find_if(state.paces.begin(), state.paces.end(), [i](auto const& seen) { return seen.id == i; });
            all.push_back({ s.xyz, 4. * s.clipdist + 164. + 20., status == STAT_ACTOR && enemySprite(s) && s.extra > 0 && !shrunkEnemy(s),
                            pace == state.paces.end() ? 30. : pace->speed });
        }
    auto& body = sprite[p.i];
    auto const cstat = body.cstat;
    body.cstat = 0;
    // With the eyes below the floor there is no way up any step, but one below whoever hovers.
    int const eyes = p.pos.z - getflorzofslope(p.cursectnum, p.pos.x, p.pos.y);
    // The game measures along both axes.
    auto const apart = [](vec3_t const& a, vec3_t const& b) { return std::max(std::abs(double(a.x) - b.x), std::abs(double(a.y) - b.y)); };
    struct Runner { vec3_t pos; int16_t sector; };
    auto const run = [&](Runner& r, int angle) {
        vec3_t to{ r.pos.x, r.pos.y, getflorzofslope(r.sector, r.pos.x, r.pos.y) + eyes };
        int16_t end = r.sector;
        clipmove(&to, &end, sintable[(angle + 512) & 2047] * (Prey * Step), sintable[angle & 2047] * (Prey * Step), 164, 4 << 8, 4 << 8, CLIPMASK0);
        if (!validSector(end)) return;
        int const floor = getflorzofslope(end, to.x, to.y);
        int const pic = sector[end].floorpicnum;
        if (std::abs(floor - getflorzofslope(r.sector, r.pos.x, r.pos.y)) > (20 << 8) || floor - getceilzofslope(end, to.x, to.y) < PHEIGHT
            || (end != p.cursectnum && (pic == HURTRAIL || pic == FLOORSLIME || pic == FLOORPLASMA))) return;
        r = { to, end };
    };
    int const steps = std::max(2, (ticks + Step - 1) / Step);
    auto const chase = [&](std::vector<Pursuer>& hunters, vec3_t const& prey) {
        double least = 1200.;
        for (auto& hunter : hunters)
        {
            double const range = std::max(1., distance(hunter.pos, prey));
            if (hunter.alive && range > 200.)
            {
                // They only slow down to attack.
                double const pace = std::min(range - 200., (range > 1000. ? 45. : hunter.speed) * Step) / range;
                hunter.pos.x += int((prey.x - hunter.pos.x) * pace);
                hunter.pos.y += int((prey.y - hunter.pos.y) * pace);
            }
            least = std::min(least, apart(hunter.pos, prey) - hunter.reach);
        }
        return least;
    };
    auto const room = [&](int first, int second, int turn) {
        auto hunters = all;
        Runner r{ p.pos, p.cursectnum };
        double least = 1200.;
        for (int n = 0; n < steps; ++n)
        {
            run(r, n < turn ? first : second);
            double const gap = chase(hunters, r.pos);
            if ((n + 2) * Step > small) least = std::min(least, gap);
        }
        return least;
    };
    // Changing one's mind all the time leads nowhere.
    auto& escape = state.escape;
    bool const underway = int32_t(escape.until - currentTick) > 0;
    int const ahead = command.fvel || command.svel ? getangle(command.fvel, command.svel) : -1;
    double best = -Unreachable;
    if (underway) best = room(escape.first, escape.second, std::max(0, int(escape.turnAt - currentTick)) / Step) + 100.;
    if (!underway && ahead >= 0 && room(ahead, ahead, 0) > 400.)
    {
        body.cstat = cstat;
        return -1;
    }
    for (int turn : { std::max(1, steps / 4), std::max(2, steps / 2) })
        for (int a = 0; a < Ways; ++a)
            for (int b = -4; b <= 4; b += 2)
            {
                int const first = a * 2048 / Ways, second = (first + b * 2048 / Ways) & 2047;
                double const left = room(first, second, turn);
                if (left <= best) continue;
                best = left;
                escape = { first, second, currentTick + turn * Step, currentTick + ticks };
            }
    body.cstat = cstat;
    return int32_t(escape.turnAt - currentTick) > 0 ? escape.first : escape.second;
}

// The view of a shrunken player is below the floor. If anything solid is within
// reach at the moment when the body is back to full size, the game takes it for
// a ceiling and crushes the player. Get away from everyone in time.
void makeRoomToGrow(DukePlayer_t const& p, SlotState& state, Plan const& plan, input_t& command)
{
    constexpr int Notice = 45, Early = 130;
    auto const& body = sprite[p.i];
    if (body.xrepeat < 34 && state.alone)
        for (int i = headspritestat[STAT_ACTOR]; i >= 0; i = nextspritestat[i])
        {
            if (!enemySprite(sprite[i]) || sprite[i].extra <= 0 || distance(sprite[i].xyz, p.pos) > 1200.) continue;
            auto pace = std::find_if(state.paces.begin(), state.paces.end(), [i](auto const& seen) { return seen.id == i; });
            if (pace == state.paces.end()) pace = state.paces.insert(state.paces.end(), { i, sprite[i].xyz, currentTick, 30. });
            uint32_t const since = currentTick - pace->at;
            if (since < 20) continue;
            if (since < 60) pace->speed = clamp(.5 * pace->speed + .5 * (distance(sprite[i].xyz, pace->pos) / since + 6.), 18., 45.);
            pace->pos = sprite[i].xyz;
            pace->at = currentTick;
        }
    bool const early = body.xrepeat <= 11 && shrunkFor(p) > Notice;
    if (body.xrepeat >= 34 || !p.on_ground || (early && (!state.alone || plan.staySmall || shrunkFor(p) > Early))) return;
    auto const& room = sector[p.cursectnum];
    if (room.floorz - room.ceilingz < PHEIGHT || room.lotag == ST_1_ABOVE_WATER || room.lotag == ST_2_UNDERWATER) return;
    struct Solid { vec3_t pos; double reach; bool alive; };
    std::vector<Solid> solids;
    bool close = false, hunted = false;
    for (int status : { STAT_DEFAULT, STAT_ACTOR, STAT_ZOMBIEACTOR, STAT_STANDABLE, STAT_PLAYER })
        for (int i = headspritestat[status]; i >= 0; i = nextspritestat[i])
        {
            auto const& s = sprite[i];
            if (i == p.i || (s.cstat & 49) != 1 || !s.xrepeat || !validSector(s.sectnum) || distance(s.xyz, p.pos) > 2600.
                || std::abs(double(s.z) - p.pos.z) > (90 << 8)) continue;
            bool const alive = enemySprite(s) && s.extra > 0;
            Solid const solid{ s.xyz, 4. * s.clipdist + 164. + 60., alive };
            close |= distance(s.xyz, p.pos) < solid.reach + (alive ? 1100. : 0.);
            hunted |= alive && status == STAT_ACTOR && distance(s.xyz, p.pos) < solid.reach + 1800.;
            solids.push_back(solid);
        }
    if (state.alone && hunted && body.xrepeat < 20)
    {
        if (currentTick - state.growAt >= 4)
        {
            state.growAt = currentTick;
            state.growAngle = outrun(p, state, std::max(4, shrunkFor(p) + 18 - body.xrepeat), command);
        }
        if (state.growAngle < 0) return;
        command.fvel = mulscale14(BotRunInput, sintable[(state.growAngle + 512) & 2047]) + p.fric.x;
        command.svel = mulscale14(BotRunInput, sintable[state.growAngle]) + p.fric.y;
        return;
    }
    if (!close || early) return;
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

// There may be a pane, a ledge or a railing in the way of every shot. Staring at
// each other leads nowhere, so leave them alone and carry on for a while.
void breakStandoff(SlotState& state, DukePlayer_t const& p, int foe)
{
    auto& standoff = state.standoff;
    int const health = sprite[p.i].extra + p.inv_amount[GET_SHIELD];
    if (standoff.futile >= 0 && (health < standoff.health || distance(p.pos, standoff.pos) > 1500. || int32_t(standoff.until - currentTick) <= 0))
        standoff.futile = -1;
    standoff.health = health;
    if (!E_SpriteIsValid(foe) || sprite[foe].picnum == APLAYER || (bossTile(sprite[foe].picnum) && !sprite[foe].pal))
    {
        if (currentTick - standoff.seenAt > TickRate) standoff.target = -1;
        return;
    }
    int tally = health + sprite[foe].extra;
    for (int const rounds : p.ammo_amount) tally += rounds;
    if (foe != standoff.target || tally != standoff.tally || distance(p.pos, standoff.pos) > 300.)
    {
        standoff.target = foe;
        standoff.tally = tally;
        standoff.pos = p.pos;
        standoff.since = currentTick;
    }
    standoff.seenAt = currentTick;
    if (currentTick - standoff.since < 4 * TickRate) return;
    standoff.futile = foe;
    standoff.until = currentTick + 20 * TickRate;
    standoff.target = -1;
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
    if ((plan.objective >= 0 && !plan.lastResort) || plan.drinking || plan.retreating) state.lastObjectiveAt = currentTick;
    if (plan.exploring >= 0 || plan.pickup >= 0 || plan.spring >= 0 || plan.targetId >= 0) state.busyAt = currentTick;
    // It has fallen off on the way there, and will do so again.
    if (plan.lostPickup >= 0 && state.wanted == plan.lostPickup)
    {
        setAside(state.failedPickups, plan.lostPickup, currentTick, 180 * TickRate);
        state.wanted = -1;
    }
    if (plan.drinking || plan.retreating) ++state.newsAt;
    // Don't wait forever for water which never comes, or doesn't help.
    if (plan.spring < 0 || !plan.waitingForTransport || sprite[p->i].extra != state.sipHealth) state.sipHealth = sprite[p->i].extra, state.sipAt = currentTick;
    else if (currentTick - state.sipAt > 8 * TickRate)
    {
        state.dryWells.emplace_back(plan.spring, currentTick + 180 * TickRate);
        state.sipAt = currentTick;
    }
    if (plan.mending) state.mendingUntil = currentTick + 4 * TickRate;
    if (plan.restocking && !state.restocked)
    {
        state.restocked = true;
        state.restockedFrom = currentTick;
    }
    if (unsigned(plan.exploring) < state.discovered.size() && plan.targetId < 0)
    {
        // Not every room on the map can be entered. Try the others then.
        auto& time = state.exploreTime;
        if (time.size() != state.discovered.size()) time.assign(state.discovered.size(), 0);
        if ((time[plan.exploring] += plan.nearGoal ? 4 : 1) > int(80 * TickRate) && !state.discovered[plan.exploring])
            state.discovered[plan.exploring] = 1;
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
    if (DUKE && rules::coop()) breakStandoff(state, *p, plan.targetId);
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
    bool shootSwitch = false, switchGun = false;
    if (DUKE && rules::coop() && p->on_ground && distance(p->pos, plan.approach) < 164.
        && plan.open && plan.weapon >= 0 && E_SpriteIsValid(plan.controlSprite)
        && std::abs(angleDifference(plan.look, fix16_to_int(p->q16ang))) < 64)
    {
        auto const& s = sprite[plan.controlSprite];
        for (int tile : { DIPSWITCH, DIPSWITCH2, DIPSWITCH3, HANDSWITCH })
            if ((s.picnum == tile || s.picnum == tile + 1) && s.lotag == plan.controlTag
                && !G_CheckActivatorMotion(plan.controlTag)
                && !reachableDoor(*p, -1, -1, plan.controlSprite, plan.controlTag))
            {
                switchGun = true;
                if (currentTick - state.usedDoorAt < TickRate / 2) break;
                plan.blocker = plan.controlSprite;
                shootSwitch = true;
                break;
            }
    }
    bool const clearBlocker = plan.targetId < 0 && !plan.placeMine && !rules::spawnProtected(slot)
        && sprite[p->i].xrepeat >= 32 && plan.weapon >= 0 && (plan.weapon == KNEE_WEAPON || p->ammo_amount[plan.weapon] > 0)
        && (shootSwitch || breakableBlocker(plan.blocker) || (plan.demolitionTarget >= 0 && plan.blocker == plan.demolitionTarget)
            || (plan.spring >= 0 && plan.blocker == plan.spring && E_SpriteIsValid(plan.spring) && sprite[plan.spring].picnum != TOILETWATER));
    vec3_t target{}, aim{};
    int16_t targetSector = -1, projectedSector = -1;
    bool floorAim = false, legsHidden = false;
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
        if (state.alone && smallLord(plan.targetId) && !visible(p->pos, p->cursectnum, target, targetSector))
        {
            Threat lord{};
            lord.pos = target, lord.id = plan.targetId, lord.sector = targetSector;
            if (exposedEdge(p->pos, p->cursectnum, lord, target) >= 40.) updatesector(target.x, target.y, &targetSector);
        }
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
            int const ground = validSector(projectedSector) ? getflorzofslope(projectedSector, aim.x, aim.y) : INT32_MAX;
            vec3_t const muzzle{ p->pos.x, p->pos.y, p->pos.z + (10 << 8) };
            for (int up : { 8, 16, 24 })
            {
                vec3_t const legs{ aim.x, aim.y, feet - (up << 8) };
                if (legs.z < aim.z || legs.z > ground - (4 << 8) || !visible(p->pos, p->cursectnum, legs, projectedSector) || !visible(muzzle, p->cursectnum, legs, projectedSector)) continue;
                aim = legs;
                break;
            }
            legsHidden = feet - aim.z > (28 << 8);
        }
        int speed = explosiveSpeed(plan.weaponKind);
        if (DUKE && speed && !plan.directAim)
        {
            // Track the target's latest motion between the worker's decisions and the shot.
            if (sector[p->cursectnum].lotag == ST_2_UNDERWATER) speed /= 2;
            auto const& enemy = sprite[plan.targetId];
            auto const motion = enemy.picnum == APLAYER ? velocity(*g_player[P_Get(plan.targetId)].ps) : drift(plan.targetId);
            auto const lead = leadOffset(p->pos, target, motion, speed);
            vec3_t const projected { target.x + lead.x, target.y + lead.y, target.z + lead.z };
            floorAim = rocketFloorAim(*p, projected, targetSector, plan.weaponKind, plan.targetId, look, horizon);
        }
        if (!floorAim)
        {
            look = getangle(aim.x - p->pos.x, aim.y - p->pos.y);
            horizon = aimHorizon(*p, aim, plan.weaponKind);
            if (DUKE && rules::coop() && plan.weaponKind == DEVISTATOR_WEAPON__STATIC) look = clearOfCorners(*p, aim, plan.targetId, look);
        }
    }
    // One more throw sets off any bomb left behind earlier as well.
    if (!ownBomb(*p) || (p->curr_weapon == HANDBOMB_WEAPON && p->kickback_pic)) state.thrownAt = currentTick;
    if (!ownBomb(*p)) state.noBombAt = currentTick;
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
    // But keep up with an enemy on the run. The devastator fires in bursts, and
    // stops as soon as the way is no longer clear.
    bool const tracking = launching && canAttack && (p->curr_weapon == DEVISTATOR_WEAPON
        || (plan.targetId == state.launchTarget && std::abs(turn) <= 48 && std::abs(pitch) <= 24));
    if (!launching) state.launchTarget = canAttack ? plan.targetId : -1;
    if (launching && !tracking && (!canAttack || launchClear(*p, g_rpgRadius))) command.q16avel = command.q16horz = 0;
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
    if (DUKE && rules::coop() && plan.open && plan.controlSprite >= 0 && p->on_ground && !p->jetpack_on && sprite[p->i].xrepeat >= 32)
        stepAside(*p, state, plan, switchGun, command);
    if (DUKE && rules::coop() && !plan.jump && plan.jumpTo < 0 && plan.crossing < 0) letGoOfRim(*p, plan.portal, command);
    if (DUKE && rules::coop() && plan.jumpTo >= 0) landOn(*p, plan, command);
    if (DUKE && rules::coop() && plan.dodging && !plan.jump && plan.jumpTo < 0 && p->on_ground && !p->jetpack_on && sprite[p->i].xrepeat >= 32
        && sector[p->cursectnum].lotag != ST_1_ABOVE_WATER && sector[p->cursectnum].lotag != ST_2_UNDERWATER)
        outrunAim(*p, state, plan, command);
    if (DUKE && rules::coop() && plan.jumpTo < 0) shunShells(*p, plan, state, command);
    if (DUKE && rules::coop() && !plan.jump && plan.jumpTo < 0) shunBoss(*p, state, command);
    // Someone who waits for the opening in one has to stand close to it.
    if (DUKE && rules::coop() && !plan.waitingForTransport && !plan.precise && !plan.open && !plan.jump && plan.jumpTo < 0
        && plan.crossing < 0 && p->on_ground) shunGears(*p, command);
    bool edge = false;
    // Don't fall out of a room while fighting or fetching something in it.
    bool const staying = DUKE && rules::coop() && plan.portal < 0 && plan.pool < 0 && plan.crossing < 0 && plan.dashTo < 0
        && (plan.targetId >= 0 || plan.objective >= 0 || plan.pickupSprite >= 0) && !plan.fleeing && plan.mineEscape < 0;
    // The leap is over upon landing, no matter who was in charge in midair.
    if (state.leapAngle >= 0)
    {
        if (state.leapAloft && p->on_ground) state.leapAngle = -1;
        state.leapAloft |= !p->on_ground;
    }
    bool const leaping = DUKE && rules::coop() && !plan.takeFall && plan.jumpTo < 0 && !plan.jump && plan.crossing < 0
        && crossHole(*p, state, plan, command, plan.portal == plan.shore ? -1 : plan.pool);
    bool const minding = !leaping && !plan.takeFall && (plan.jumpTo < 0 || !DUKE || !rules::coop());
    if (minding) edge = brakeAtHazard(*p, command, plan.portal == plan.shore ? -1 : plan.pool, plan.jetpackLanding, staying);
    if (DUKE && rules::coop() && p->on_ground && !plan.jump && plan.jumpTo < 0 && plan.crossing < 0 && plan.pool < 0 && !plan.takeFall
        && !plan.placeMine && plan.mineEscape < 0 && sector[p->cursectnum].lotag != ST_1_ABOVE_WATER && sector[p->cursectnum].lotag != ST_2_UNDERWATER
        && sprite[p->i].yrepeat >= 32 && !rules::spawnProtected(slot))
        dodgeBlasts(*p, slot, plan, command);
    if (DUKE && rules::coop() && sprite[p->i].xrepeat < 34) makeRoomToGrow(*p, state, plan, command);
    if (!pistons.empty()) timePistons(*p, command);
    if (DUKE && rules::coop()) leaveClosingDoor(*p, plan, command);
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
    if (plan.drinking && std::abs(turn) <= 96) command.bits |= BIT(SK_OPEN);
    bool const wallSwitch = plan.panelWall >= 0 && plan.controlTag > 0;
    confirmControl(state, *p);
    if (plan.open && (plan.controlSprite >= 0 || wallSwitch) && DUKE && rules::coop())
        for (auto const& other : slotStates)
            if ((wallSwitch ? other.plan.panelWall == plan.panelWall : other.plan.controlSprite == plan.controlSprite)
                && currentTick - other.usedDoorAt < TickRate / 2)
                panelClosed = false;
    if (plan.open && panelClosed && !p->toggle_key_flag && (!useDoor || (currentTick - state.usedDoorAt >= TickRate / 2
        && std::abs(turn) <= 64 && reachableDoor(*p, doorWall, plan.doorSector, plan.controlSprite, plan.controlTag)
        && (plan.controlSprite < 0 || controlAhead(*p, plan.controlSprite)))))
    {
        command.bits |= BIT(SK_OPEN);
        state.usedDoorAt = currentTick;
        controlUsed(state);
        if (plan.latching) rememberControl(state, plan.controlTag), watchControl(state);
    }
    if (DUKE && rules::coop() && !plan.crouch && state.stuck >= 12 && (currentTick & 15) < 8 && hopFree(*p, command)) command.bits |= BIT(SK_JUMP);
    if (DUKE && rules::coop() && !plan.crouch && hopOverSlime(*p, command))
    {
        command.bits |= BIT(SK_JUMP);
        state.hoppedAt = currentTick;
    }
    bool swimDown = false;
    if (plan.jump && (p->jetpack_on || plan.jumpTo >= 0 || (currentTick & 7) > 2
        || (DUKE && rules::coop() && sector[p->cursectnum].lotag == ST_2_UNDERWATER && !pauseStroke(*p)))) command.bits |= BIT(SK_JUMP);
    bool const levelling = plan.swimDepth != INT32_MAX && DUKE && validSector(p->cursectnum)
        && sector[p->cursectnum].lotag == ST_2_UNDERWATER && state.stuck < 12;
    if (plan.open && plan.controlSprite >= 0 && std::abs(turn) <= 96 && jumpForControl(*p, plan.controlSprite)) command.bits |= BIT(SK_JUMP);
    if (levelling)
    {
        // Allow for the way it takes to come to a halt.
        int64_t const speed = p->vel.z;
        int64_t const depth = p->pos.z + speed * std::abs(speed) / 512;
        command.bits &= ~(BIT(SK_JUMP) | BIT(SK_CROUCH));
        if (depth > plan.swimDepth + 512) command.bits |= BIT(SK_JUMP);
        swimDown = depth < plan.swimDepth - 512;
    }
    // The game waits for the key to be released before it accepts another jump.
    if (DUKE && rules::coop() && p->on_ground && !p->jetpack_on && p->jumping_toggle && !p->jumping_counter
        && validSector(p->cursectnum) && sector[p->cursectnum].lotag != ST_2_UNDERWATER) command.bits &= ~BIT(SK_JUMP);
    if (levelling ? swimDown : (plan.crouch && !standForPlank(*p, command) && !sunkBelowDuct(*p, command)) || crouchForStomp)
        command.bits |= BIT(SK_CROUCH);
    if (DUKE && rules::coop() && state.alone) diveBeside(*p, state, command);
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
    // The game neither changes weapons nor uses the medkit for as long as the key
    // for a kick is held, or while the leg is still up.
    if (DUKE && rules::coop() && (p->quick_kick || (underfoot < 0 && canAttack && plan.weapon >= 0 && plan.weapon != p->curr_weapon)))
        command.bits &= ~BIT(SK_QUICK_KICK);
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
    // Treading on someone while the weapons change leaves the next one stuck. It
    // only works again after changing to another one.
    else if (DUKE && rules::coop() && p->last_weapon >= 0 && !p->weapon_pos && !p->kickback_pic && !p->knee_incs && !p->holster_weapon)
    {
        command.bits &= ~BIT(SK_FIRE);
        if (!p->interface_toggle_flag) command.bits |= uint32_t((p->curr_weapon == KNEE_WEAPON ? PISTOL_WEAPON : KNEE_WEAPON) + 1) << SK_WEAPON_BITS;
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
            if ((covered && ready && !inOwnBlast(*p, p->pos, p->cursectnum))
                // One which had to be left behind can stay there.
                || (currentTick - state.thrownAt > 6 * TickRate && currentTick - state.thrownAt < 18 * TickRate
                    && (health > ownBlastDamage(*p) + 20 || (state.alone && !ownBlastDamage(*p))))) command.bits |= BIT(SK_FIRE);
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
        int const splash = p->curr_weapon == RPG_WEAPON ? g_rpgRadius
            : DUKE && rules::coop() && p->curr_weapon == DEVISTATOR_WEAPON ? projectileSplashRadius(DEVISTATOR_WEAPON__STATIC, g_rpgRadius) : 0;
        bool const mine = splash && sprite[plan.blocker].picnum == TRIPBOMB && distance(sprite[plan.blocker].xyz, { hit.x, hit.y, hit.z }) < 600.
            && rocketClearance(*p, aim, look, splash);
        // Whatever else is in front of it has to go as well.
        bool const cover = DUKE && rules::coop() && breakableBlocker(plan.blocker) && breakableBlocker(hit.sprite);
        // A switch only gets one shot at a time, don't waste it on a gun still coming up.
        bool const ready = !shootSwitch || (!p->weapon_pos && !p->kickback_pic && !p->holster_weapon);
        if (ready && (hit.sprite == plan.blocker || crack || mine || cover) && (!DUKE || !rules::coop() || launchClear(*p, splash, crack ? distance(p->pos, sprite[plan.blocker].xyz) - 200. : Unreachable)) && (!plan.rideShot || ridingOutOfSight(*p, plan.demolitionTarget)))
        {
            command.bits |= BIT(SK_FIRE);
            if (shootSwitch)
            {
                command.fvel = clamp(-p->vel.x / (64 * TICSPERFRAME), -BotRunInput, BotRunInput);
                command.svel = clamp(-p->vel.y / (64 * TICSPERFRAME), -BotRunInput, BotRunInput);
                state.asideUntil = currentTick;
                state.usedDoorAt = currentTick;
                controlUsed(state);
                if (plan.latching) rememberControl(state, plan.controlTag), watchControl(state);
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
        bool const caught = DUKE && rules::coop() && (plan.weaponKind == FREEZE_WEAPON__STATIC || plan.weaponKind == SHRINKER_WEAPON__STATIC)
            && (legsHidden || !boltClear(*p, target, plan.targetId));
        // The crystal takes a moment to leave, and a rocket does as well.
        bool const asleep = state.alone && untouchable(plan.targetId);
        bool const unsteady = DUKE && rules::coop() && !p->kickback_pic && (splash || p->curr_weapon == SHRINKER_WEAPON)
            && landingSpoilsShot(*p, p->curr_weapon == SHRINKER_WEAPON ? 14 : 6);
        // One crystal is enough.
        bool spare = true;
        if (DUKE && rules::coop() && p->curr_weapon == SHRINKER_WEAPON)
        {
            if (p->kickback_pic) state.rayTarget = plan.targetId, state.caughtBolts = state.blockedRay.ticks = 0;
            if (rayUnderway(*p, plan.targetId)) state.rayAt = currentTick;
            // The effect only shows a moment after the hit. Someone else next
            // to the target needs another one.
            spare = !shrinkingEnemy(plan.targetId) && sprite[plan.targetId].xrepeat >= SmallestShrinkable && (plan.targetId != state.rayTarget || currentTick - state.rayAt > 8);
            if (plan.targetId != state.rayTarget || (state.rayAt && currentTick - state.rayAt >= 3 * TickRate)) state.wakeShots = 0;
            if (p->ammo_amount[SHRINKER_WEAPON] < state.crystals) ++state.wakeShots;
            state.crystals = p->ammo_amount[SHRINKER_WEAPON];
            // The first hit only wakes up a battlelord, so the second one has to follow at once. Don't waste more on that.
            if (sprite[plan.targetId].statnum == STAT_ZOMBIEACTOR && plan.targetId == state.rayTarget && state.rayAt
                && currentTick - state.rayAt < 3 * TickRate) spare = state.wakeShots == 1 && smallLord(plan.targetId);
        }
        // The crystal takes ten ticks to leave, which is plenty of time to turn. Where
        // both of them will be by then is what matters, not where the bot looks now.
        bool const windingUp = state.alone && p->curr_weapon == SHRINKER_WEAPON && !p->kickback_pic && spare && !unsteady && !asleep
            && std::abs(turn) < 700 && visible(p->pos, p->cursectnum, target, targetSector) && crystalMiss(*p, plan.targetId, 11, command) < 500.;
        if (windingUp) command.bits |= BIT(SK_FIRE);
        else if ((aligned || canFinishAim) && spare && !delayExplosiveShot(*p, plan, splash)
            && visible(p->pos, p->cursectnum, target, targetSector)
            && (!DUKE || !rules::coop() || launchClear(*p, splash))
            && !caught && !unsteady && !asleep
            && (floorAim || (rocketClearance(*p, aim, look, splash)
                && visible(p->pos, p->cursectnum, aim, projectedSector)))
            && !(splash && DUKE && rules::coop() && enemyAhead(*p, look, splash))) command.bits |= BIT(SK_FIRE);
        if (DUKE && rules::coop() && p->curr_weapon == RPG_WEAPON && p->on_ground && p->kickback_pic < 5 && enemyAhead(*p, look, g_rpgRadius))
        {
            // Let them come. Running towards them spoils the shot.
            double const ax = sintable[(look + 512) & 2047] / 16384., ay = sintable[look & 2047] / 16384.;
            double const ahead = (command.fvel - p->fric.x) * ax + (command.svel - p->fric.y) * ay;
            if (ahead > 0.)
            {
                command.fvel -= int(ahead * ax);
                command.svel -= int(ahead * ay);
            }
        }
        if (splash && aligned && !asleep && !p->kickback_pic && !p->weapon_pos && !(command.bits & BIT(SK_FIRE)))
        {
            if (++state.heldFire >= 6) state.noLaunchUntil = currentTick + 2 * TickRate;
        }
        else if (caught && aligned && !asleep && !p->weapon_pos && !(state.alone && p->curr_weapon == SHRINKER_WEAPON && p->kickback_pic))
        {
            if (state.alone && p->curr_weapon == SHRINKER_WEAPON)
            {
                if (state.blockedRay.target != plan.targetId) state.blockedRay = { plan.targetId, 0, currentTick, p->pos };
                state.blockedRay.from = p->pos;
                if (++state.blockedRay.ticks >= int(3 * TickRate))
                {
                    state.blockedRay.ticks = 0;
                    state.blockedRay.until = currentTick + 20 * TickRate;
                }
            }
            // A commander won't stay behind it for long.
            bool const flying = sprite[plan.targetId].picnum == COMMANDER || sprite[plan.targetId].picnum == COMMANDERSTAYPUT;
            // Nothing else is as good against a battlelord, and changing weapons takes longer than a few steps.
            bool const lord = state.alone && p->curr_weapon == SHRINKER_WEAPON && smallLord(plan.targetId);
            // Nor is there any use in waiting for it while strafing.
            bool const standoff = ++state.caughtBolts >= int(2 * TickRate);
            if (++state.heldFire >= (lord ? 20 : flying && distance(p->pos, target) > 1500. ? 15 : 6) || standoff)
            {
                state.noBoltUntil = currentTick + (standoff ? 10 : flying ? 2 : 4) * TickRate;
                if (standoff) state.caughtBolts = 0;
                state.noBoltTarget = plan.targetId;
            }
        }
        else state.heldFire = 0;
        // Launch from the spot which has just been checked. In co-op, the check
        // allows for the way a running player covers in the meantime.
        if (splash && (command.bits & BIT(SK_FIRE)) && (!DUKE || !rules::coop())) command.fvel = command.svel = 0;
    }
    // The way ahead was only checked from this height.
    if (DUKE && rules::coop() && (command.bits & BIT(SK_FIRE)) && (p->curr_weapon == RPG_WEAPON || p->curr_weapon == DEVISTATOR_WEAPON))
        command.bits &= ~BIT(SK_JUMP);
    if (launching)
    {
        saveLaunch(*p, command);
        if (!canAttack) command.fvel = command.svel = 0;
        command.bits &= ~BIT(SK_JUMP);
    }
    if (canAttack && state.alone) saveCrystal(*p, plan.targetId, command);
    if (!plan.jump && plan.jumpTo < 0 && !plan.takeFall)
        trailRocket(*p, p->on_ground || sector[p->cursectnum].lotag == ST_2_UNDERWATER, command);
    if (leaping) driveLeap(*p, state, command);
    if (DUKE && rules::coop() && plan.hiding && !canAttack) windUpInCover(*p, state, command);
    if (DUKE && rules::coop() && !plan.withdrawing && !snipe(*p, state, plan, command)) strikeFromCover(*p, state, plan, command);
    if (DUKE && state.alone && !plan.withdrawing) windUpAhead(*p, state, plan, command);
    if (DUKE && rules::coop()) passRotors(*p, command);
    if (DUKE && rules::coop() && !plan.dash) passWires(*p, state, command);
    // Whatever has changed the course in the meantime, such as a rocket to dodge,
    // a deadly fall is worse.
    if (minding && state.alone && !plan.jump) brakeAtHazard(*p, command, plan.portal == plan.shore ? -1 : plan.pool, plan.jetpackLanding, staying);
    if (state.alone && !leaping) landShort(*p, command);
    if (DUKE && rules::coop()) flyDown(*p, state, edge, command);
    if (DUKE && rules::coop()) flyAround(*p, state, command);
    if (DUKE && rules::coop()) stayOverPool(*p, command);
    if (DUKE && rules::coop()) fightFromDepths(*p, state, command);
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
    bossGround.reset();
    std::fill(trails.begin(), trails.end(), Trail{});
    currentMask = currentTick = nextSnapshot = 0;
}

void stop()
{
    worker.stop();
    reset();
}

} }
#endif // NETCODE_DISABLE
