// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "build.h"

namespace rnet
{
constexpr double ProjectileExtrapolationTicks = 4;

struct ProjectileFlight
{
    vec3_t position;
    vec3_t step;
    vec3_t correction;
    double correctionTicks;

    vec3_t sample(double ageInGameTicks, double horizonTicks = ProjectileExtrapolationTicks) const
    {
        double const elapsed = clamp(ageInGameTicks, 0.0, horizonTicks);
        double const remaining = max(0.0, 1.0 - elapsed / correctionTicks);
        auto const axis = [elapsed, remaining](int32_t origin, int32_t velocity, int32_t offset) {
            double const coordinate = origin + elapsed * velocity + remaining * offset;
            return int32_t(clamp(coordinate, double(INT32_MIN), double(INT32_MAX)));
        };
        return { axis(position.x, step.x, correction.x), axis(position.y, step.y, correction.y),
                 axis(position.z, step.z, correction.z) };
    }
};

inline ProjectileFlight projectileFlight(vec3_t authoritative, vec3_t perTickDisplacement, vec3_t displayed)
{
    auto const difference = [](int32_t previous, int32_t current) {
        return int32_t(clamp(int64_t(previous) - current, int64_t(INT32_MIN), int64_t(INT32_MAX)));
    };
    vec3_t const correction{ difference(displayed.x, authoritative.x), difference(displayed.y, authoritative.y),
                             difference(displayed.z, authoritative.z) };
    // Build's Z coordinates have 16 times the resolution of X and Y.
    auto const dot = [](vec3_t a, vec3_t b) {
        return double(a.x) * b.x + double(a.y) * b.y + double(a.z) * b.z / 256.0;
    };
    double const speedSquared = dot(perTickDisplacement, perTickDisplacement);
    double const ahead = speedSquared > 0 ? dot(correction, perTickDisplacement) / speedSquared : 0.0;
    // An already advanced local preview eases toward the server trajectory
    // while continuing forward along the authoritative direction.
    return { authoritative, perTickDisplacement, correction, max(3.0, ahead * 1.5) };
}
}
