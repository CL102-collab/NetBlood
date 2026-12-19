// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "rnet_bot.h"

namespace rnet { namespace baselinebots {
void update(uint32_t tick, uint32_t botMask);
input_t input(int slot);
void clearSlot(int slot);
void reset();
void stop();
} }
