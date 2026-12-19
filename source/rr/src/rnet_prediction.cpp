// SPDX-License-Identifier: GPL-2.0-or-later
#include "duke3d.h"
#include "gameexec.h"
#include "rnet.h"
#include "rnet_prediction.h"
#include "rnet_rules.h"
#include "../../blood/src/netprotocol.h"

namespace rnet
{
namespace
{
double localCommandTime = -1;
constexpr double AutomapCorrectionMs = 3 * 1000.0 / TickRate;
AutomapView automapCorrection{};
double automapCorrectionTime = 0;

int predictionFraction(double now)
{
    if (localCommandTime < 0) return 65536;
    double const elapsed = (now - localCommandTime) * TickRate / 1000.0;
    return int(clamp(elapsed, 0.0, 1.0) * 65536);
}

fix16_t angleDelta(fix16_t from, fix16_t to)
{
    return ((to + F16(1024) - from) & 0x7ffffff) - F16(1024);
}

AutomapView rawAutomapView(double now)
{
    int const ratio = predictionFraction(now);
    return { { omypos.x + mulscale16(mypos.x - omypos.x, ratio),
               omypos.y + mulscale16(mypos.y - omypos.y, ratio) },
             omyang + mulscale16(angleDelta(omyang, myang), ratio) };
}

struct WeaponPrediction
{
    DukePlayer_t state{};
    uint32_t replayAfter = 0;
    bool skipOldReplay = false;
    bool hasSnapshot = false;
    bool awaitingSelection = false;
    bool projected = false;
} weaponPrediction;

bool canPredictWeapon(int player)
{
    if (!DUKE || RR || NAM_WW2GI || REALITY || DEER || !canPredictMovement(player) ||
        !playing(player) || rules::cinematicPlaying() || ud.pause_on ||
        VM_HaveEvent(EVENT_FIRE) || VM_HaveEvent(EVENT_CHANGEWEAPON) || VM_HaveEvent(EVENT_QUICKKICK))
        return false;

    auto const& p = *g_player[player].ps;
    return (p.gm & MODE_GAME) && !(p.gm & (MODE_MENU | MODE_TYPE | MODE_SENDTOWHOM)) &&
        !p.dead_flag && sprite[p.i].extra > 0 && !p.over_shoulder_on;
}
}

bool canPredictMovement(int player)
{
    if (!client() || !inGame() || rules::frozen() || player != myconnectindex ||
        unsigned(player) >= MAXPLAYERS || !g_player[player].ps || rules::downed(player) || rules::spectating(player))
        return false;

    auto const& p = *g_player[player].ps;
    return unsigned(p.i) < MAXSPRITES && sprite[p.i].statnum < MAXSTATUS &&
        unsigned(p.cursectnum) < unsigned(numsectors) && p.newowner < 0;
}

int predictionInterpolationFraction()
{
    return predictionFraction(timerGetFractionalTicks());
}

AutomapView predictedAutomapView(double now)
{
    auto view = rawAutomapView(now);
    int const remaining = int(65536 * clamp(1.0 - (now - automapCorrectionTime) / AutomapCorrectionMs, 0.0, 1.0));
    view.position.x += mulscale16(automapCorrection.position.x, remaining);
    view.position.y += mulscale16(automapCorrection.position.y, remaining);
    view.angle += mulscale16(automapCorrection.angle, remaining);
    return view;
}

void reconcileAutomapView(AutomapView const& previous, double now)
{
    // A noncontinuous prediction reset clears the correction and the input clock.
    if (localCommandTime < 0) return;
    auto const current = rawAutomapView(now);
    automapCorrection = { { previous.position.x - current.position.x, previous.position.y - current.position.y },
                          angleDelta(current.angle, previous.angle) };
    automapCorrectionTime = now;
}

void resetPrediction(bool preserveInterpolation)
{
    if (unsigned(myconnectindex) >= MAXPLAYERS || !g_player[myconnectindex].ps) return;
    auto const& p = *g_player[myconnectindex].ps;
    mypos = p.pos; myvel = p.vel;
    myang = p.q16ang; myhoriz = p.q16horiz; myhorizoff = p.q16horizoff; mycursectnum = p.cursectnum;
    myjumpingcounter = p.jumping_counter; myjumpingtoggle = p.jumping_toggle;
    myonground = p.on_ground; myhardlanding = p.hard_landing; myreturntocenter = p.return_to_center;
    my_moto_speed = p.moto_speed; my_not_on_water = p.not_on_water; my_moto_on_ground = p.moto_on_ground;
    my_moto_do_bump = p.moto_do_bump; my_moto_bump_fast = p.moto_bump_fast;
    my_moto_on_oil = p.moto_on_oil; my_moto_on_mud = p.moto_on_mud;
    my_moto_bump = p.moto_bump; my_moto_bump_target = p.moto_bump_target; my_moto_turb = p.moto_turb;
    my_stairs = p.stairs;

    // A snapshot can acknowledge all pending commands partway through the
    // current interval. Keep its old endpoint until the next movement step.
    if (!preserveInterpolation)
    {
        omypos = mypos; omyang = myang; omyhoriz = myhoriz; omyhorizoff = myhorizoff;
        localCommandTime = -1;
        automapCorrection = {};
    }
}

void predict(const input_t& input, bool replay)
{
    if (!canPredictMovement(myconnectindex)) return;

    // The legacy predictor reads its sector before testing it, so repair an
    // unsuccessful preceding collision query before entering it again.
    if (mycursectnum < 0 || mycursectnum >= numsectors) resetPrediction();
    if (mycursectnum < 0 || mycursectnum >= numsectors) return;

    int const oldIndex = predictfifoplc;
    int const ring = oldIndex & (MOVEFIFOSIZ-1);
    input_t const saved = inputfifo[ring][myconnectindex];
    inputfifo[ring][myconnectindex] = input;
    // Net_DoPrediction changes only my* movement/view fields and its history;
    // its temporary sprite collision-mask change is restored before return.
    // In particular this does not execute P_ProcessInput, CON, or G_MoveWorld.
    Net_DoPrediction();
    inputfifo[ring][myconnectindex] = saved;
    predictfifoplc = oldIndex;
    if (!replay)
    {
        localCommandTime = timerGetFractionalTicks();
        ototalclock = totalclock;
    }
}

void clearWeaponPrediction()
{
    weaponPrediction = {};
}

void suspendWeaponProjection()
{
    weaponPrediction.projected = false;
}

void resetWeaponPrediction(uint32_t lastInput, uint32_t acknowledgedInput)
{
    if (!canPredictWeapon(myconnectindex))
    {
        clearWeaponPrediction();
        return;
    }

    auto const& player = *g_player[myconnectindex].ps;
    // Inputs already in flight at a new life or after a passive view belong
    // to the old presentation. Resume from the authoritative weapon state.
    if (!weaponPrediction.hasSnapshot || weaponPrediction.state.i != player.i)
    {
        weaponPrediction.replayAfter = lastInput;
        weaponPrediction.skipOldReplay = true;
    }
    if (weaponPrediction.skipOldReplay && !netwire::newer(weaponPrediction.replayAfter, acknowledgedInput))
        weaponPrediction.skipOldReplay = false;

    weaponPrediction.state = player;
    weaponPrediction.hasSnapshot = true;
    weaponPrediction.awaitingSelection = false;
    weaponPrediction.projected = false;
}

void predictWeapon(const input_t& input, uint32_t sequence, bool replay)
{
    if (!canPredictWeapon(myconnectindex))
    {
        clearWeaponPrediction();
        return;
    }
    if (input.bits & ((15u << SK_WEAPON_BITS) | BIT(SK_HOLSTER)))
    {
        weaponPrediction.awaitingSelection = true;
        weaponPrediction.projected = false;
    }
    if (!weaponPrediction.hasSnapshot || weaponPrediction.awaitingSelection ||
        (replay && weaponPrediction.skipOldReplay && !netwire::newer(sequence, weaponPrediction.replayAfter)))
        return;

    auto& state = weaponPrediction.state;
    if (unsigned(mycursectnum) < unsigned(numsectors))
    {
        state.opos.z = state.pos.z;
        state.pos = mypos;
        state.q16ang = myang;
        state.q16horiz = myhoriz;
        state.q16horizoff = myhorizoff;
        state.cursectnum = mycursectnum;
    }
    P_PredictWeapon(myconnectindex, state, input.bits, replay ? 0u : sequence);
    weaponPrediction.projected = true;
}

const DukePlayer_t* predictedWeaponPlayer(int player)
{
    if (!weaponPrediction.projected || !canPredictWeapon(player))
        return nullptr;

    auto const& predicted = weaponPrediction.state;
    auto const& authoritative = *g_player[player].ps;
    // Let snapshot interpolation finish ordinary switches. A predicted idle
    // frame can also be newer than an authoritative frame still firing.
    bool const animated = predicted.kickback_pic || authoritative.kickback_pic ||
                          predicted.quick_kick != authoritative.quick_kick ||
                          predicted.last_quick_kick != authoritative.last_quick_kick;
    bool const changedWeapon = predicted.curr_weapon != authoritative.curr_weapon ||
                               predicted.holster_weapon != authoritative.holster_weapon;
    return animated || changedWeapon ? &predicted : nullptr;
}
} // namespace rnet
