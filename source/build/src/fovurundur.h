// Inverse projection shared by the indexed framebuffer and hardware renderers.
#pragma once

#include <cmath>
#include <stdint.h>

class FovuRundurProjection
{
    // Keep a little more vertical magnification at the sides to reduce the
    // bowing of horizontal lines typical of cylindrical projections.
    static constexpr float squeeze = 0.125f;
    float curvature;

public:
    float const centerY;

    FovuRundurProjection(int32_t viewRange, float aimY) : centerY(aimY)
    {
        // BUILD's aspect-corrected viewing range is tan(horizontal FOV / 2)
        // in 16.16. At the side of a rectilinear view, a small round object
        // is stretched horizontally by sec(half FOV) relative to its height.
        float const tangent = viewRange / 65536.f;
        float const stretch = std::sqrt(1.f + tangent * tangent);
        // Match that ratio with the inverse map's edge derivatives:
        // (1 + 2 * curvature) * (1 + squeeze * curvature) = stretch.
        float const b = 2.f + squeeze;
        curvature = 2.f * (stretch - 1.f) / (b + std::sqrt(b * b + 8.f * squeeze * (stretch - 1.f)));
    }

    struct Column { float x, yScale; };

    // Screen coordinates run from -1 to 1. Keep verticals straight, the
    // center isotropic and both horizontal limits fixed, without overscan.
    Column column(float x) const
    {
        float const zoom = 1.f + curvature * (1.f - x * x);
        return { x / zoom, 1.f / (zoom + squeeze * curvature * x * x) };
    }

    // Measure Y downwards from the reticle. Recover some vertical coverage
    // near the top and bottom, reaching the original image at all four corners.
    // Source Y = centerY + rowOffset(y) * column(x).yScale.
    float rowOffset(float y) const
    {
        float const dy = y - centerY;
        float const t = dy / (dy < 0.f ? 1.f + centerY : 1.f - centerY);
        return dy * (1.f + squeeze * curvature * t * t);
    }
};
