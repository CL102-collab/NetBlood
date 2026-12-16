// SPDX-License-Identifier: GPL-2.0-or-later
#include "enet.h"
#include "netmaster.h"

#include <chrono>
#include <cstdio>
#include <thread>

#if defined(__has_include)
# if __has_include("netmaster_defaults.generated.h")
#  include "netmaster_defaults.generated.h"
# endif
#endif

namespace
{
bool sameRegistration(const netmaster::Registration& first, const netmaster::Registration& second)
{
    return first.game == second.game && first.cipher == second.cipher;
}

bool checkRegistrationDefaults(const netmaster::Registration& configured)
{
    using netmaster::Game;
    using netmaster::Registration;
    using netmaster::registrationWithDefaults;

    const Game games[] = { Game::NBlood, Game::Rednukem };
#ifdef NBLOOD_MASTER_DEFAULT_GAMENAME
    const Registration defaults[] = {
        { NBLOOD_MASTER_DEFAULT_GAMENAME, NBLOOD_MASTER_DEFAULT_CIPHER },
        { REDNUKEM_MASTER_DEFAULT_GAMENAME, REDNUKEM_MASTER_DEFAULT_CIPHER },
    };
#else
    const Registration defaults[] = { {}, {} };
#endif
    const Registration overrides[] = { configured, { configured.game, "" }, { "", configured.cipher } };

    for (unsigned i = 0; i < 2; ++i)
    {
        if (!sameRegistration(registrationWithDefaults({}, games[i]), defaults[i]))
        {
            std::fputs("Unexpected GameSpy registration defaults\n", stderr);
            return false;
        }
        for (auto const& override : overrides)
        {
            if (!sameRegistration(registrationWithDefaults(override, games[i]), override))
            {
                std::fputs("GameSpy registration override was changed\n", stderr);
                return false;
            }
        }
    }
    return true;
}

bool checkServerNames()
{
    using netmaster::serverNameError;
    return serverNameError("").empty() && serverNameError("Copper Foundry Arena").empty() &&
        !serverNameError("Copper Foundry Arena!").empty() && !serverNameError(" ").empty() &&
        !serverNameError("line\nbreak").empty() && !serverNameError("\\hostname\\fake").empty() &&
        !serverNameError("^1Colored").empty() && !serverNameError("\xc3\xa9").empty();
}
}

int main(int argc, char** argv)
{
    if (argc != 6 || enet_initialize() != 0) return 1;

    netmaster::Browser browser;
    const netmaster::Registration registration{argv[1], argv[2]};
    const bool usesDefaults = checkRegistrationDefaults(registration);
    browser.refresh({"bad\\name", registration.cipher}, argv[3]);
    const bool rejectsName = !browser.pending() && browser.error().find("MasterGameName") != std::string::npos;
    browser.refresh({registration.game, ""}, argv[3]);
    const bool rejectsCipher = !browser.pending() && browser.error().find("MasterGameCipher") != std::string::npos;

    browser.refresh(registration, argv[3]);
    bool populatedEarly = false;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(8);
    while (browser.pending() && std::chrono::steady_clock::now() < deadline)
    {
        if (!browser.entries().empty()) populatedEarly = true;
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }

    const auto entries = browser.entries();
    const bool success = usesDefaults && checkServerNames() && rejectsName && rejectsCipher && !browser.pending() &&
        browser.error().empty() && populatedEarly &&
        entries.size() == 1 && entries[0].endpoint == argv[4] && entries[0].ping >= 0 &&
        entries[0].country.empty() && entries[0].info.name == argv[5] && entries[0].info.mode == "Co-op" &&
        entries[0].info.map == "E1M1" && entries[0].info.players == 2 &&
        entries[0].info.maxPlayers == 16 && entries[0].info.passworded;
    if (!success)
        std::fprintf(stderr, "Unexpected browse result (%zu entries, pending %d, early %d): %s\n",
                     entries.size(), browser.pending(), populatedEarly, browser.error().c_str());
    browser.cancel();
    enet_deinitialize();
    return success ? 0 : 1;
}
