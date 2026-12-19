// SPDX-License-Identifier: GPL-2.0-only
#pragma once

#include "fix16.h"
#include "controls.h"

#include <cstdint>

// Called by the authoritative simulation with the set of occupied bot slots.
void netBotUpdate(uint16_t botMask);
GINPUT netBotInput(int player);
void netBotReset();
