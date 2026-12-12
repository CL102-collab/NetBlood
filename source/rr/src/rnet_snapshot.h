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

// Temporarily draw moving geometry and its riders on the same snapshot clock.
// Gameplay and prediction use the latest authoritative coordinates.
class WorldInterpolation
{
public:
    WorldInterpolation(int ratio, bool enabled);
    ~WorldInterpolation();
    WorldInterpolation(const WorldInterpolation&) = delete;
    WorldInterpolation& operator=(const WorldInterpolation&) = delete;

    void restore();

private:
    bool active;
};
}
