// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

struct _ENetHost;
struct _ENetPeer;

// Rednukem's authoritative protocol is independent of Blood and of legacy demos.
namespace rnet
{
namespace rules { struct HostSettings; }

constexpr uint32_t Protocol = 5;
constexpr uint16_t ValidationRevision = 1; // Expanded map and snapshot validation.
constexpr uint32_t ValidationRevisionTag = 0x524e0000; // ENet connect data carries the revision in the low 16 bits.
constexpr uint16_t JoinProofConnectBit = 0x8000; // Keep handshake capability independent of the gameplay protocol.
constexpr uint32_t ClientConnectData = ValidationRevisionTag | JoinProofConnectBit | ValidationRevision;
constexpr uint8_t JoinAuthenticationVersion = 1;
constexpr unsigned TickRate = 30;
constexpr size_t MaxMessage = 16u * 1024u * 1024u;
enum Message : uint8_t
{
    Hello = 1, Authenticate, Reject, Welcome, Ready, Input, Snapshot, SnapshotAck, AuthenticateProof, ReadyHumans,
    ContentFirst = 32, SocialFirst = 64, RulesFirst = 96, PresenceFirst = 128,
};
bool active();
bool server();
bool client();
bool dedicated();
bool playback();
bool inGame();
int snapshotInterpolationFraction();
int expectedSnapshotIntervalMs();
int movingSpriteInterpolationFraction();
uint32_t tick();
uint32_t mapSerial();
int localPlayer();
int maxPlayers();
bool connected(int player);
bool playing(int player);
bool bot(int player);
uint32_t connectedSince(int player);
uint32_t ping(int player);
std::string address(int player);
std::string endpoint();
_ENetHost* host();
_ENetPeer* peer(int player);
// On clients, player=-1 addresses the server. On servers it addresses all peers.
// Set includeInAutoServerDemo to false for private messages.
void send(int player, uint8_t type, const std::vector<uint8_t>& data, bool reliable = true, bool includeInAutoServerDemo = true);
#ifdef NETCODE_DISABLE
inline uint32_t appliedInputSequence(int) { return 0; }
inline void sendUnrecorded(int, uint8_t, const std::vector<uint8_t>&) {}
#else
uint32_t appliedInputSequence(int player);
void sendUnrecorded(int player, uint8_t type, const std::vector<uint8_t>& data);
#endif
void broadcast(uint8_t type, const std::vector<uint8_t>& data, bool reliable = true);
void disconnect(const std::string& reason = std::string());
void reject(int player, const std::string& reason);
void connect(const std::string& address);
void setPassword(const char* password);
bool canHost();
constexpr char ListenPortBindError[] = "Could not bind the UDP port.";
bool startListen(const std::string& map, int players, int minimumPlayers, int port, const char* password,
                 const rules::HostSettings& settings, std::string& error);
bool passwordRetryPending();
void retryPassword();
void cancelPasswordPrompt();
void setDedicated(bool value);
void setMaxPlayers(int value);
void queueMap(const std::string& map, bool restart = false);
std::string mapName();
bool mapLoaded(const char* path, uint32_t crc);
void contentReady(int player);
void fail(const std::string& reason);
void status();
void pump();
void updateConnections();
void startup();
void shutdown();
void gameTick();
bool waitForIdleServer();
void draw();
void registerCommands();
bool earlyArguments(int& argc, const char* const*& argv, int& exitCode);
bool argument(int argc, const char* const* argv, int& index);
void validateArguments();
bool record(const char* path);
void stopRecord();
bool play(const char* path);

// Interactive packet playback uses elapsed recording ticks across map changes.
struct DemoPlayback
{
    bool active = false, paused = false, seeking = false;
    uint64_t position = 0, duration = 0;
    uint32_t tickRate = TickRate;
    double speed = 1.0;
    std::string error;
};
bool canPlayDemos();
bool playDemo(const char* path, std::string& error);
void stopDemo();
DemoPlayback demoPlayback();
void cycleDemoView();
void setDemoPaused(bool paused);
void setDemoSpeed(double speed);
void seekDemo(uint64_t position);
}
