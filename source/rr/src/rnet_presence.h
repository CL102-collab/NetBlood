// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace rnet { namespace presence {
// Returns true when the invocation is complete (registration or an error).
// A valid external launch consumes its arguments by setting argc to one.
bool earlyArguments(int& argc, const char* const* argv, int& exitCode);
bool parseArgument(int argc, const char* const* argv, int& index);
bool externalLaunch();
bool selectDiscordLaunchGroup();
std::vector<std::string> discordRestartArguments();
void registerCommands();
void startup();
void pump();
// Called only at the outer game-loop boundary (never during loading/cinematics).
void applyPendingJoin();
void shutdown();
// Must run before destroying the game ENet host.
void detachHost();
void mapChanged();
void sendAdvertisement(int player);
bool handle(int player, uint8_t type, const uint8_t* data, size_t size);
int remoteHumanPlayerCount();
// Borrowed address from the local listen host's STUN result, or nullptr.
const char* stunEndpoint(unsigned& portChanges);
#ifdef __EMSCRIPTEN__
// Borrowed local address from the browser bridge, or nullptr.
const char* localListenEndpoint();
#endif
// The STUN-mapped UDP port of either kind of server, or zero when unknown.
uint16_t stunPort();
// Numeric IP and port of the server peer on a live client.
std::string connectedServerEndpoint();
std::string joinUri();
} }
