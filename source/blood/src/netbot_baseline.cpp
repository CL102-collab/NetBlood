// SPDX-License-Identifier: GPL-2.0-or-later
#include "compat.h"
#include "netbot_baseline.h"

#define netBotUpdate netBaselineBotUpdate
#define netBotInput netBaselineBotInput
#define netBotReset netBaselineBotReset

// The benchmark build supplies the previous policy source verbatim.
#include "nblood_policy.inc"
