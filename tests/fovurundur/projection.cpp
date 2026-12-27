// SPDX-License-Identifier: GPL-2.0-only
#include "../../source/build/src/fovurundur.h"

#include <cassert>
#include <initializer_list>

int main()
{
    for (float aspect : { 4.f/3, 16.f/9, 21.f/9, 32.f/9 })
    for (int fov : { 70, 90, 120, 140 })
    for (float aim : { 0.f, -0.1f })
    {
        float const tangent = std::tan(fov * (3.14159265f / 360.f)) * aspect * 0.75f;
        FovuRundurProjection const projection(int32_t(tangent * 65536), aim);
        assert(projection.column(0).x == 0 && projection.rowOffset(aim) == 0);
        auto const edge = projection.column(1);
        assert(edge.x == 1 && projection.column(-1).x == -1);
        // A small sphere at the horizontal limit should no longer stretch.
        float const dx = (edge.x - projection.column(1.f - 0.0001f).x) / 0.0001f;
        float const stretch = std::sqrt(1.f + tangent * tangent);
        assert(std::abs(dx / edge.yScale / stretch - 1.f) < 0.003f);

        // In-place Classic rendering depends on every sample being on the
        // same side of the aim point and no farther out than its destination.
        float lastX = -2.f;
        for (int i = -128; i <= 128; ++i)
        {
            float const x = i / 128.f;
            auto const column = projection.column(x);
            assert(column.x > lastX && column.x * x >= 0.f && std::abs(column.x) <= std::abs(x));
            lastX = column.x;
            float lastY = -2.f;
            for (int j = -128; j <= 128; ++j)
            {
                float const y = j / 128.f;
                float const offset = projection.rowOffset(y) * column.yScale;
                assert(offset * (y - aim) >= 0.f && std::abs(offset) <= std::abs(y - aim) + 1e-6f);
                assert(aim + offset > lastY);
                lastY = aim + offset;
            }
        }
    }
}
