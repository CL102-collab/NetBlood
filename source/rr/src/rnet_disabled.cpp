// SPDX-License-Identifier: GPL-2.0-or-later
// Keep offline games and legacy demos usable in builds configured NETCODE=0.
#include "duke3d.h"
#include "rnet.h"

#ifdef NETCODE_DISABLE
namespace rnet
{
namespace
{
void unavailable() { OSD_Printf("Multiplayer is unavailable in this NETCODE=0 build.\n"); }
int statusCommand(osdcmdptr_t) { unavailable(); return OSDCMD_OK; }
}
bool active() { return false; }
bool server() { return false; }
bool client() { return false; }
bool dedicated() { return false; }
bool playback() { return false; }
bool inGame() { return false; }
int snapshotInterpolationFraction() { return 65536; }
int expectedSnapshotIntervalMs() { return 0; }
int movingSpriteInterpolationFraction() { return 65536; }
uint32_t tick() { return 0; }
uint32_t mapSerial() { return 0; }
int localPlayer() { return myconnectindex; }
int maxPlayers() { return 1; }
bool connected(int player) { return player == myconnectindex; }
bool playing(int player) { return player == myconnectindex; }
bool bot(int) { return false; }
uint32_t connectedSince(int) { return 0; }
uint32_t ping(int) { return 0; }
std::string address(int) { return {}; }
std::string endpoint() { return {}; }
_ENetHost* host() { return nullptr; }
_ENetPeer* peer(int) { return nullptr; }
void send(int, uint8_t, const std::vector<uint8_t>&, bool, bool) {}
void broadcast(uint8_t, const std::vector<uint8_t>&, bool) {}
void disconnect(const std::string&) {}
void reject(int, const std::string&) {}
void connect(const std::string&) { unavailable(); }
void setPassword(const char*) {}
bool canHost() { return false; }
bool startListen(const std::string&, int, int, int, const char*, const rules::HostSettings&, std::string& error)
{
    error = "Multiplayer is unavailable in this build.";
    return false;
}
bool passwordRetryPending() { return false; }
void retryPassword() { unavailable(); }
void cancelPasswordPrompt() {}
void setDedicated(bool) {}
void setMaxPlayers(int) {}
void queueMap(const std::string&, bool) { unavailable(); }
std::string mapName() { return {}; }
bool mapLoaded(const char*, uint32_t) { return true; }
void contentReady(int) {}
void fail(const std::string& reason) { OSD_Printf("NET error: %s\n",reason.c_str()); }
void status() { unavailable(); }
void pump() {}
void updateConnections() {}
void startup() {}
void shutdown() {}
void gameTick() {}
bool waitForIdleServer() { return false; }
void draw() {}
void registerCommands()
{
    for (const char* name : {"net_status","net_disconnect","net_record","net_stoprecord","net_playback","servername"})
        OSD_RegisterFunction(name,"Multiplayer unavailable in a NETCODE=0 build",statusCommand);
}
bool earlyArguments(int&, const char* const*&, int&) { return false; }
bool argument(int, const char* const* argv, int& index)
{
    const char* arg = argv[index];
    if (!Bstrcasecmp(arg,"-dedicated") || !Bstrcasecmp(arg,"-server") ||
        !Bstrcasecmp(arg,"-minplayers") || !Bstrncasecmp(arg,"-minplayers=",sizeof("-minplayers=")-1) ||
        !Bstrcasecmp(arg,"-recordserverdemos") || !Bstrcasecmp(arg,"-instanthitscan") ||
        !Bstrcasecmp(arg,"-exitlevel") ||
        !Bstrcasecmp(arg,"-client") || !Bstrcasecmp(arg,"-connect") ||
        !Bstrcasecmp(arg,"-port") || !Bstrcasecmp(arg,"-password") ||
        !Bstrcasecmp(arg,"-rconpassword") || !Bstrncasecmp(arg,"-rconpassword=",sizeof("-rconpassword=")-1) ||
        !Bstrcasecmp(arg,"-servername") || !Bstrncasecmp(arg,"-servername=",sizeof("-servername=")-1))
    {
        initprintf("Multiplayer requires a build compiled with NETCODE=1.\n");
        G_GameExit("Multiplayer requires a build compiled with NETCODE=1.");
        ++index;
        return true;
    }
    return false;
}
void validateArguments() {}
bool record(const char*) { unavailable(); return false; }
void stopRecord() {}
bool play(const char*) { unavailable(); return false; }
bool canPlayDemos() { return false; }
bool playDemo(const char*, std::string& error)
{
    error = "Packet demos require a build compiled with NETCODE=1.";
    return false;
}
void stopDemo() {}
DemoPlayback demoPlayback() { return {}; }
void cycleDemoView() {}
void setDemoPaused(bool) {}
void setDemoSpeed(double) {}
void seekDemo(uint64_t) {}
} // namespace rnet
#endif
