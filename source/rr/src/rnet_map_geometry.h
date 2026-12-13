// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <cstddef>
#include <cstdint>
#include <vector>

namespace rnet {
struct MapWallLinks
{
    int point2, nextwall, nextsector;
};

// Some maps retain a collapsed two-wall sector at an existing portal. Its
// walls point to the portal's two sides, which are still linked to each other.
// The caller has already checked that both walls are owned by this sector.
template<class ReadWall>
bool isCollapsedPortalSector(int first, const std::vector<int16_t>& wallSector, ReadWall readWall)
{
    const auto a = readWall(first);
    const auto b = readWall(first + 1);
    if (a.point2 != first + 1 || b.point2 != first)
        return false;

    const auto owner = [&](int wall)
    {
        return wall >= 0 && std::size_t(wall) < wallSector.size() ? int(wallSector[wall]) : -1;
    };
    const int sector = wallSector[first];
    const int sectorA = owner(a.nextwall), sectorB = owner(b.nextwall);
    if (sectorA < 0 || sectorB < 0 || sectorA == sector || sectorB == sector || sectorA == sectorB ||
        a.nextsector != sectorA || b.nextsector != sectorB)
        return false;

    const auto sideA = readWall(a.nextwall);
    const auto sideB = readWall(b.nextwall);
    return sideA.nextwall == b.nextwall && sideA.nextsector == sectorB &&
           sideB.nextwall == a.nextwall && sideB.nextsector == sectorA;
}
}
