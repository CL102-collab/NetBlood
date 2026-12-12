// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <cstdint>
#include <string>
#include <vector>

namespace rnet
{
// Canonical presentation state. Never a savegame, native structure dump, or CON
// program. A client must load matching content before applying a snapshot.
bool capture(std::vector<uint8_t>& bytes, std::string& error);
bool validate(const std::vector<uint8_t>& bytes, std::string& error);
bool apply(const std::vector<uint8_t>& bytes, int localSlot, bool interpolatePresentation, std::string& error);

struct WeaponView
{
    int weapon;
    int drop;
};

WeaponView weaponView(int player);

// Temporarily use snapshot geometry for drawing. Gameplay and prediction
// continue to use the latest authoritative coordinates.
class GeometryInterpolation
{
public:
    explicit GeometryInterpolation(int ratio);
    ~GeometryInterpolation();
    GeometryInterpolation(const GeometryInterpolation&) = delete;
    GeometryInterpolation& operator=(const GeometryInterpolation&) = delete;

    void restore();

private:
    bool active;
};
}
