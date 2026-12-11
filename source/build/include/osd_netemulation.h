// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#ifndef NETCODE_DISABLE
#include "enet.h"
#include "osd.h"
#include <cstdlib>

template <int Maximum, void (*SetValue)(int)>
int osdcmd_set_netemulation(osdcmdptr_t parm)
{
    if (parm->numparms != 1)
        return OSDCMD_SHOWHELP;

    const char *const argument = parm->parms[0];
    char *end;
    long const value = std::strtol(argument, &end, 10);
    if (end == argument || *end != '\0' || value < 0 || value > Maximum)
        return OSDCMD_SHOWHELP;

    SetValue(static_cast<int>(value));
    OSD_Printf("%s %ld\n", parm->name, value);
    return OSDCMD_OK;
}

inline void OSD_RegisterNetEmulationCommands()
{
    OSD_RegisterFunction("net_fakelag", "net_fakelag <0-999>: add fixed delay in ms to incoming and outgoing packets (default 0)",
                         osdcmd_set_netemulation<999, enet_netEmulationSetLag>);
    OSD_RegisterFunction("net_fakejitter", "net_fakejitter <0-999>: add a random delay from 0 to this many ms per incoming or outgoing packet (default 0)",
                         osdcmd_set_netemulation<999, enet_netEmulationSetJitter>);
    OSD_RegisterFunction("net_fakeloss", "net_fakeloss <0-100>: drop this percentage of incoming and outgoing packets (default 0)",
                         osdcmd_set_netemulation<100, enet_netEmulationSetLoss>);
}
#endif
