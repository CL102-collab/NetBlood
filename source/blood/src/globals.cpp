//-------------------------------------------------------------------------
/*
Copyright (C) 2010-2019 EDuke32 developers and contributors
Copyright (C) 2019 Nuke.YKT

This file is part of NBlood.

NBlood is free software; you can redistribute it and/or
modify it under the terms of the GNU General Public License version 2
as published by the Free Software Foundation.

This program is distributed in the hope that it will be useful,
but WITHOUT ANY WARRANTY; without even the implied warranty of
MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.

See the GNU General Public License for more details.

You should have received a copy of the GNU General Public License
along with this program; if not, write to the Free Software
Foundation, Inc., 51 Franklin Street, Fifth Floor, Boston, MA  02110-1301, USA.
*/
//-------------------------------------------------------------------------
#include <stdlib.h>

#include "compat.h"
#include "build.h"
#include "blood.h"
#include "common_game.h"
#include "demo.h"
#include "globals.h"
#include "resource.h"
#include "renderlayer.h"


bool gGameFatalError = false;
ud_setup_t gSetup;
ClockTicks gFrameClock;
ClockTicks gFrameTicks;
int gFrame;
int gFrameRate;
int gGamma;

char gVersionString[16];
int gVersionPal;

Resource gSysRes;

static const char *_module;
static int _line;

void _SetErrorLoc(const char *pzFile, int nLine)
{
    _module = pzFile;
    _line = nLine;
}

void _ThrowError(const char *pzFormat, ...)
{
    gGameFatalError = true;
    char buffer[1024];
    va_list args;
    va_start(args, pzFormat);
    vsnprintf(buffer, sizeof(buffer), pzFormat, args);
    va_end(args);
    LOG_F(ERROR, "%s(%i): %s", _module, _line, buffer);
    if (gDemoRunValidation)
        DemoValidationError(buffer);
    if (gDedicated)
    {
        // Service startup failures must not open a modal dialog or require input.
        Bfflush(NULL);
        QuitGame();
    }

    // NOTE: if NDEBUG is defined, this is a no-op (handled in build/include/compat.h)
    debug_break();

#ifdef WM_MSGBOX_WINDOW
    char titlebuf[256];
    Bsprintf(titlebuf, APPNAME " %s", s_buildRev);
    wm_msgbox(titlebuf, "%s(%i): %s\n", _module, _line, buffer);
#endif

    Bfflush(NULL);
    QuitGame();
}

// by NoOne: show warning msgs in game instead of throwing errors (in some cases)
void _consoleSysMsg(const char* pzFormat, ...) {

    char buffer[1024];
    va_list args;
    va_start(args, pzFormat);
    vsprintf(buffer, pzFormat, args);
    OSD_Printf(OSDTEXT_RED "%s(%i): %s\n", _module, _line, buffer);
}

void __dassert(const char * pzExpr, const char * pzFile, int nLine)
{
    LOG_F(ERROR, "Assertion failed: %s in file %s at line %i", pzExpr, pzFile, nLine);
    if (gDemoRunValidation)
        DemoValidationError(pzExpr);

    // NOTE: if NDEBUG is defined, this is a no-op (handled in build/include/compat.h)
    debug_break();

#ifdef WM_MSGBOX_WINDOW
    char titlebuf[256];
    Bsprintf(titlebuf, APPNAME " %s", s_buildRev);
    wm_msgbox(titlebuf, "Assertion failed: %s in file %s at line %i\n", pzExpr, pzFile, nLine);
#endif

    Bfflush(NULL);
    exit(0);
}

void InitVersionString(void)
{
    constexpr int kHudHashLength = 6;
    char const * const branchEnd = strstr(s_buildRev, "]-");
    char const * const separator = branchEnd ? branchEnd + 1 : strchr(s_buildRev, '-');
    if (separator && strspn(separator + 1, "0123456789abcdefABCDEF") >= kHudHashLength)
    {
        Bstrncpyz(gVersionString, separator + 1, kHudHashLength + 1);
        gVersionPal = branchEnd ? 9 : 0;
        return;
    }

    Bstrncpyz(gVersionString, s_buildRev, sizeof(gVersionString));

    char * const pHyphen = strchr(gVersionString, '-');
    if (pHyphen != nullptr)
        pHyphen[0] = '\0';

    char * const pBracket = strchr(gVersionString, '[');
    if (pBracket != nullptr)
    {
        pBracket[0] = '\0';
        gVersionPal = 9;
    }
}
