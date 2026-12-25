// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <cstdint>

struct _ENetHost;

// Wait for datagrams without consuming them. Returns false when the server should yield normally.
bool enetWaitForIdleHost(_ENetHost* host, uint32_t timeout);
