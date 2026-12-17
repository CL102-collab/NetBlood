// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <string>
#include <vector>

struct _ENetAddress;
struct _ENetHost;

namespace netrcon
{
using Command = std::vector<std::string>;
using Execute = std::string (*)(const Command&);

std::string setServerPassword(const std::string& password);
int intercept(_ENetHost* host);
void pumpServer(_ENetHost* host, Execute execute);
void resetServer();

void registerConsole(bool (*connectedAddress)(_ENetAddress&));
void pumpClient();
}
