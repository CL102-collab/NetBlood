// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <cstdint>
#include <limits>

namespace netbotbenchmark
{
struct Options
{
    uint32_t seed = 0;
    int baselineSlot = 0;
    int ticks = 0;
};

inline Options& options()
{
    static Options value;
    return value;
}

inline bool active() { return options().ticks != 0; }

inline bool number(const char* text, uint32_t& result)
{
    if (!text || !*text) return false;
    result = 0;
    for (auto digit = text; *digit; ++digit)
    {
        if (*digit < '0' || *digit > '9') return false;
        uint32_t const value = *digit - '0';
        if (result > (std::numeric_limits<uint32_t>::max() - value) / 10) return false;
        result = result * 10 + value;
    }
    return true;
}

inline bool parse(const char* seed, const char* baselineSlot, const char* ticks)
{
    uint32_t seedValue, slotValue, tickValue;
    if (!number(seed, seedValue) || !number(baselineSlot, slotValue) || slotValue > 1
        || !number(ticks, tickValue) || !tickValue || tickValue > uint32_t(std::numeric_limits<int>::max()))
        return false;

    options() = {seedValue, int(slotValue), int(tickValue)};
    return true;
}
}
