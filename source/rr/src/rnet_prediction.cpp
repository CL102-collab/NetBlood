// SPDX-License-Identifier: GPL-2.0-or-later
#include "duke3d.h"
#include "rnet.h"
#include "rnet_prediction.h"
#include "rnet_rules.h"

namespace rnet
{
namespace
{
double localCommandTime = -1;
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
    if (localCommandTime < 0) return 65536;
    double const elapsed = (timerGetFractionalTicks() - localCommandTime) * TickRate / 1000.0;
    return int(clamp(elapsed, 0.0, 1.0) * 65536);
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
} // namespace rnet
