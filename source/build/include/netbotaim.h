// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <algorithm>
#include <cmath>

// Find the first positive time at which a projectile can intercept a moving
// target in the XY plane. Use the same distance and time units for both
// velocities. A miss or an already coincident target gets no lead.
inline double netBotInterceptTime(double dx, double dy, double vx, double vy, double speed, double maxTime)
{
    double const distanceSquared = dx * dx + dy * dy;
    double const radialVelocity = dx * vx + dy * vy;
    double const speedDifference = vx * vx + vy * vy - speed * speed;
    double const discriminant = radialVelocity * radialVelocity - speedDifference * distanceSquared;
    if (speed <= 0 || discriminant < 0)
        return 0;

    // This form of the quadratic root also covers equal projectile and
    // target speeds, when the quadratic reduces to a linear equation.
    double const denominator = std::sqrt(discriminant) - radialVelocity;
    return denominator > 0 ? std::min(distanceSquared / denominator, maxTime) : 0;
}
