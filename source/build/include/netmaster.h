// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

struct _ENetHost;

namespace netmaster
{
constexpr std::size_t kMasterConfigSize = 1024;
constexpr char kDefaultMasters[] = "master.333networks.com, master.errorist.eu, master.gonespy.com, "
                                   "master-au.unrealarchive.org, master.noccer.de, master.newbiesplayground.net, "
                                   "master.eatsleeput.com, master.frag-net.com, master.nofisto.com, shadowmavericks.com";

struct Registration
{
    std::string game, cipher;
};

enum class Game { NBlood, Rednukem };
Registration registrationWithDefaults(const Registration& configured, Game game);

struct ServerInfo
{
    std::string mode, map;
    int players = 0, maxPlayers = 0;
    bool passworded = false;
};

struct Entry
{
    std::string endpoint, country;
    int ping = -1;
    ServerInfo info;
};

class Server
{
public:
    Server();
    ~Server();
    std::string start(_ENetHost* host, const Registration& registration, const char* label, const char* masters);
    void setPublicPort(uint16_t port);
    void pump();
    void stop();
    int intercept(_ENetHost* host, ServerInfo (*getInfo)());

private:
    struct State;
    std::unique_ptr<State> m_state;
};

class Browser
{
public:
    void refresh(const Registration& registration, const char* masters);
    void cancel();
    bool pending() const;
    std::string error() const;
    std::vector<Entry> entries() const;

private:
    struct Job;
    std::shared_ptr<Job> m_job;
};
}
