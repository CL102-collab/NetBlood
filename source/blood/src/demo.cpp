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
#include <stdio.h>
#include <string.h>
#include "common.h"
#include "common_game.h"
#include "keyboard.h"
#include "control.h"
#include "osd.h"
#include "mmulti.h"

#include "blood.h"
#include "controls.h"
#include "demo.h"
#include "demo_validate.h"
#include "demoplayer.h"
#include "fire.h"
#include "fx_man.h"
#include "gamemenu.h"
#include "globals.h"
#include "inifile.h"
#include "levels.h"
#include "menu.h"
#include "messages.h"
#include "misc.h"
#include "music.h"
#include "network.h"
#include "player.h"
#include "screen.h"
#include "sfx.h"
#include "sound.h"
#include "view.h"

bool gDemoRunValidation = false;
bool gDemoValidationPassed = false;

static constexpr int nInputSize = 17;
static constexpr int nInputSizeLegacy = 22;

static struct
{
    char pendingFile[BMAX_PATH];
    const char *error = "";
    bool active = false;
    bool closing = false;
    bool paused = false;
    int32_t currentTick = 0;
    int32_t totalTicks = 0;
    int32_t goalTick = -1;
    int32_t speedPercent = 100;
    double pendingTicks = 0;
    double lastUpdate = 0;
} gDemoPlayer;

bool Demo_OpenPlayer(const char *filename)
{
    if (gDedicated || gDemoRunValidation || gDemo.at0 || netIsLive())
    {
        gDemoPlayer.error = "Input demo playback is unavailable here.";
        return false;
    }

    size_t const length = filename ? Bstrlen(filename) : 0;
    if (length < 5 || length >= sizeof(gDemoPlayer.pendingFile) || Bstrcasecmp(filename + length - 4, ".dem"))
    {
        gDemoPlayer.error = "Choose a DEM input demo file.";
        return false;
    }

    Bstrcpy(gDemoPlayer.pendingFile, filename);
    gDemoPlayer.error = "";
    gDemoPlayer.closing = false;
    return true;
}

void Demo_ClosePlayer()
{
    gDemoPlayer.pendingFile[0] = '\0';
    gDemoPlayer.closing = gDemoPlayer.active;
}

bool Demo_PlayerIsActive() { return gDemoPlayer.active; }
bool Demo_PlayerOpenPending() { return gDemoPlayer.pendingFile[0] != '\0'; }
const char *Demo_GetPlayerError() { return gDemoPlayer.error; }

DemoPlayerStatus Demo_GetPlayerStatus()
{
    if (!gDemoPlayer.active)
        return { true, false, false, 0, 0, 100 };

    bool const seeking = gDemoPlayer.goalTick >= 0;
    bool const finished = gDemoPlayer.currentTick == gDemoPlayer.totalTicks && !seeking;
    return { gDemoPlayer.paused || finished, finished, seeking, gDemoPlayer.currentTick,
             gDemoPlayer.totalTicks, gDemoPlayer.speedPercent };
}

static void Demo_ResetPlayerClock()
{
    gDemoPlayer.pendingTicks = 0;
    gDemoPlayer.lastUpdate = timerGetFractionalTicks();
}

static void Demo_SilenceEffects()
{
    sndKillAllSounds();
    sfxKillAllSounds();
    FX_StopAllSounds();
}

void Demo_SeekPlayer(int32_t tick)
{
    if (!gDemoPlayer.active)
        return;

    tick = clamp(tick, 0, gDemoPlayer.totalTicks);
    if (tick != gDemoPlayer.currentTick && gDemoPlayer.goalTick < 0)
        Demo_SilenceEffects();
    gDemoPlayer.goalTick = tick == gDemoPlayer.currentTick ? -1 : tick;
    Demo_ResetPlayerClock();
}

void Demo_SetPlayerPaused(bool paused)
{
    if (!gDemoPlayer.active)
        return;

    if (!paused && Demo_GetPlayerStatus().finished)
        Demo_SeekPlayer(0);
    else if (paused && !gDemoPlayer.paused)
        Demo_SilenceEffects();
    if (gDemoPlayer.paused != paused)
        Demo_ResetPlayerClock();
    gDemoPlayer.paused = paused;
}

void Demo_StepPlayer(int32_t ticks)
{
    if (!gDemoPlayer.active)
        return;

    Demo_SetPlayerPaused(true);
    int64_t const cursor = gDemoPlayer.goalTick >= 0 ? gDemoPlayer.goalTick : gDemoPlayer.currentTick;
    Demo_SeekPlayer(clamp<int64_t>(cursor + ticks, 0, gDemoPlayer.totalTicks));
}

void Demo_SetPlayerSpeed(int32_t percent)
{
    if (gDemoPlayer.active)
        gDemoPlayer.speedPercent = clamp(percent, 25, 400);
}

static int nValidationPassed = 0;
static int nValidationSkipped = 0;
static uint32_t nValidationInputs = 0;

EDUKE32_NORETURN void DemoValidationError(const char *message, const char *demoName)
{
    LOG_F(ERROR, "1.21 Validation Failed: %s%s%s", message, demoName ? ": " : "", demoName ? demoName : "");
    ShutDown();
    Bexit(1);
}

static const char *DemoValidationSkipReason(const char *name)
{
    // Preserve NotBlood's compiler exclusions; never derive skips from a failed run.
#if !defined USING_LTO
    if (!Bstrcasecmp(name, "/validatedemos/TEST038.DEM"))
        return "upstream exclusion without LTO";
#endif
#if defined(__GNUC__) && __GNUC__ >= 15
    if (!Bstrcasecmp(name, "/validatedemos/TEST085.DEM")
        || !Bstrcasecmp(name, "/validatedemos/TEST096.DEM")
        || !Bstrcasecmp(name, "/validatedemos/TEST098.DEM"))
        return "upstream exclusion with GCC 15 or newer";
#endif
    UNREFERENCED_PARAMETER(name);
    return NULL;
}

static const DEMOVALIDATE *DemoValidationInfo(const char *name)
{
    for (auto const &entry : gDemoValidate)
        if (!Bstrcasecmp(name, entry.zName))
            return &entry;
    return NULL;
}

static bool DemoValidPlayerList(const DEMOHEADER &header)
{
    if (header.nNetPlayers < 1 || header.nNetPlayers > kInputDemoPlayerSlots ||
        unsigned(header.nMyConnectIndex) >= kInputDemoPlayerSlots)
        return false;

    bool seen[kInputDemoPlayerSlots] = {};
    int playerCount = 0;
    for (int player = header.nConnectHead; player != -1; player = header.connectPoints[player])
    {
        if (unsigned(player) >= kInputDemoPlayerSlots || seen[player])
            return false;
        seen[player] = true;
        ++playerCount;
    }
    return playerCount == header.nNetPlayers && seen[header.nMyConnectIndex];
}

static void DemoValidationCheckHeader(const DEMOHEADER &header, int fileLength, const char *name)
{
    auto const *info = DemoValidationInfo(name);
    if (!info)
        DemoValidationError("No expected result for demo", name);
    if (header.signature != 0x1a4d4544 || header.nVersion != BloodVersion)
        DemoValidationError("Expected a DOS 1.21 demo", name);
    if (header.nInputCount <= 0 || header.nInputCount != info->nInputTicks)
        DemoValidationError("Recorded input count does not match baseline", name);
    if (header.nNetPlayers != 1 || header.nMyConnectIndex != 0
        || header.nConnectHead != 0 || header.connectPoints[0] != -1)
        DemoValidationError("Expected a single-player demo", name);
    // Some upstream fixtures intentionally shorten nInputCount to a checkpoint
    // while retaining the remaining complete input records in the file.
    int const inputBytes = fileLength - int(sizeof(DEMOHEADER) + sizeof(GAMEOPTIONSLEGACY));
    if (inputBytes < 22 * header.nInputCount || inputBytes % 22 != 0)
        DemoValidationError("Truncated demo inputs", name);
}

int nBuild = 0;

void ReadGameOptionsLegacy(GAMEOPTIONS &gameOptions, GAMEOPTIONSLEGACY &gameOptionsLegacy)
{
    gameOptions.nGameType = gameOptionsLegacy.nGameType;
    gameOptions.nDifficulty = gameOptionsLegacy.nDifficulty;
    gameOptions.nDifficultyQuantity = gameOptionsLegacy.nDifficulty;
    gameOptions.nDifficultyHealth = gameOptionsLegacy.nDifficulty;
    gameOptions.nEpisode = gameOptionsLegacy.nEpisode;
    gameOptions.nLevel = gameOptionsLegacy.nLevel;
    strcpy(gameOptions.zLevelName, gameOptionsLegacy.zLevelName);
    strcpy(gameOptions.zLevelSong, gameOptionsLegacy.zLevelSong);
    gameOptions.nTrackNumber = gameOptionsLegacy.nTrackNumber;
    strcpy(gameOptions.szSaveGameName, gameOptionsLegacy.szSaveGameName);
    strcpy(gameOptions.szUserGameName, gameOptionsLegacy.szUserGameName);
    gameOptions.nSaveGameSlot = gameOptionsLegacy.nSaveGameSlot;
    gameOptions.picEntry = gameOptionsLegacy.picEntry;
    gameOptions.uMapCRC = gameOptionsLegacy.uMapCRC;
    gameOptions.nMonsterSettings = gameOptionsLegacy.nMonsterSettings;
    gameOptions.uGameFlags = gameOptionsLegacy.uGameFlags;
    gameOptions.uNetGameFlags = gameOptionsLegacy.uNetGameFlags;
    gameOptions.nWeaponSettings = gameOptionsLegacy.nWeaponSettings;
    gameOptions.nItemSettings = gameOptionsLegacy.nItemSettings;
    gameOptions.nRespawnSettings = gameOptionsLegacy.nRespawnSettings;
    gameOptions.nTeamSettings = gameOptionsLegacy.nTeamSettings;
    gameOptions.nMonsterRespawnTime = gameOptionsLegacy.nMonsterRespawnTime;
    gameOptions.nWeaponRespawnTime = gameOptionsLegacy.nWeaponRespawnTime;
    gameOptions.nItemRespawnTime = gameOptionsLegacy.nItemRespawnTime;
    gameOptions.nSpecialRespawnTime = gameOptionsLegacy.nSpecialRespawnTime;
}

CDemo gDemo;

CDemo::CDemo()
{
    nBuild = 4;
    at0 = 0;
    at1 = 0;
    at3 = 0;
    hPFile = -1;
    hRFile = NULL;
    atb = 0;
    pFirstDemo = NULL;
    pCurrentDemo = NULL;
    nDemosFound = 0;
    at2 = 0;
    memset(&atf, 0, sizeof(atf));
    m_bLegacy = false;
}

CDemo::~CDemo()
{
    at0 = 0;
    at1 = 0;
    at3 = 0;
    atb = 0;
    memset(&atf, 0, sizeof(atf));
    if (hPFile >= 0)
    {
        kclose(hPFile);
        hPFile = -1;
    }
    if (hRFile != NULL)
    {
        fclose(hRFile);
        hRFile = NULL;
    }
    auto pNextDemo = pFirstDemo;
    for (auto pDemo = pFirstDemo; pDemo != NULL; pDemo = pNextDemo)
    {
        pNextDemo = pDemo->pNext;
        delete pDemo;
    }
    pFirstDemo = NULL;
    pCurrentDemo = NULL;
    nDemosFound = 0;
    m_bLegacy = false;
}

bool CDemo::Create(const char *pzFile)
{
    char buffer[BMAX_PATH];
    char vc = 0;
    if (at0 || at1)
        ThrowError("CDemo::Create called during demo record/playback process.");
    if (!pzFile)
    {
        for (int i = 0; i < 8 && !vc; i++)
        {
            if (G_ModDirSnprintf(buffer, BMAX_PATH, "%s0%02d.dem", BloodIniPre, i))
                return false;
            if (access(buffer, F_OK) != -1)
                vc = 1;
        }
        if (vc == 1)
        {
            hRFile = fopen(buffer, "wb");
            if (hRFile == NULL)
                return false;
        }
    }
    else
    {
        G_ModDirSnprintfLite(buffer, BMAX_PATH, pzFile);
        hRFile = fopen(buffer, "wb");
        if (hRFile == NULL)
            return false;
    }
    at0 = 1;
    atb = 0;
    return true;
}

void CDemo::Write(GINPUT *pPlayerInputs)
{
    dassert(pPlayerInputs != NULL);
    if (!at0)
        return;
    if (atb == 0)
    {
        atf.signature = 0x1a4d4445; // '\x1aMDE';
        atf.nVersion = BYTEVERSION;
        atf.nBuild = nBuild;
        atf.nInputCount = 0;
        atf.nNetPlayers = gNetPlayers;
        atf.nMyConnectIndex = myconnectindex;
        atf.nConnectHead = connecthead;
        memcpy(atf.connectPoints, connectpoint2, sizeof(atf.connectPoints));
        if (!DemoValidPlayerList(atf))
        {
            LOG_F(WARNING, "Use packet demos to record multiplayer sessions with more than %d player slots", kInputDemoPlayerSlots);
            Close();
            return;
        }
        memcpy(&m_gameOptions, &gGameOptions, sizeof(gGameOptions));
#if B_BIG_ENDIAN == 1
        atf.signature = B_LITTLE32(atf.signature);
        atf.nVersion = B_LITTLE16(atf.nVersion);
        atf.nBuild = B_LITTLE32(atf.nBuild);
        atf.nInputCount = B_LITTLE32(atf.nInputCount);
        atf.nNetPlayers = B_LITTLE32(atf.nNetPlayers);
        atf.nMyConnectIndex = B_LITTLE16(atf.nMyConnectIndex);
        atf.nConnectHead = B_LITTLE16(atf.nConnectHead);
        for (int i = 0; i < kInputDemoPlayerSlots; ++i)
            atf.connectPoints[i] = B_LITTLE16(atf.connectPoints[i]);
#endif
        bool const headerWritten = fwrite(&atf, sizeof(DEMOHEADER), 1, hRFile) == 1;
#if B_BIG_ENDIAN == 1
        m_gameOptions.nEpisode = B_LITTLE32(m_gameOptions.nEpisode);
        m_gameOptions.nLevel = B_LITTLE32(m_gameOptions.nLevel);
        m_gameOptions.nTrackNumber = B_LITTLE32(m_gameOptions.nTrackNumber);
        m_gameOptions.nSaveGameSlot = B_LITTLE16(m_gameOptions.nSaveGameSlot);
        m_gameOptions.picEntry = B_LITTLE32(m_gameOptions.picEntry);
        m_gameOptions.uMapCRC = B_LITTLE32(m_gameOptions.uMapCRC);
        m_gameOptions.uGameFlags = B_LITTLE32(m_gameOptions.uGameFlags);
        m_gameOptions.uNetGameFlags = B_LITTLE32(m_gameOptions.uNetGameFlags);
        m_gameOptions.nMonsterRespawnTime = B_LITTLE32(m_gameOptions.nMonsterRespawnTime);
        m_gameOptions.nWeaponRespawnTime = B_LITTLE32(m_gameOptions.nWeaponRespawnTime);
        m_gameOptions.nItemRespawnTime = B_LITTLE32(m_gameOptions.nItemRespawnTime);
        m_gameOptions.nSpecialRespawnTime = B_LITTLE32(m_gameOptions.nSpecialRespawnTime);
#endif
        if (fwrite(&m_gameOptions, sizeof(GAMEOPTIONS), 1, hRFile) == 1 && headerWritten)
            viewSetSystemMessage("Demo recording started");
    }
    for (int p = connecthead; p >= 0; p = connectpoint2[p])
    {
        memcpy(&at1aa[atb&1023], &pPlayerInputs[p], sizeof(GINPUT));
        atb++;
        if((atb&(kInputBufferSize-1))==0)
            FlushInput(kInputBufferSize);
    }
}

void CDemo::Close(void)
{
    if (at0 && atb > 0)
    {
        if (atb&(kInputBufferSize-1))
            FlushInput(atb&(kInputBufferSize-1));
        atf.nInputCount = atb;
#if B_BIG_ENDIAN == 1
        atf.nInputCount = B_LITTLE32(atf.nInputCount);
#endif
        fseek(hRFile, 0, SEEK_SET);
        fwrite(&atf, sizeof(DEMOHEADER), 1, hRFile);
        fwrite(&m_gameOptions, sizeof(GAMEOPTIONS), 1, hRFile);
    }
    if (hPFile >= 0)
    {
        kclose(hPFile);
        hPFile = -1;
    }
    if (hRFile != NULL)
    {
        fclose(hRFile);
        hRFile = NULL;
    }
    at0 = 0;
    at1 = 0;
    m_bLegacy = false;
}

bool CDemo::SetupPlayback(const char *pzFile, bool interactive)
{
    at0 = 0;
    at1 = 0;
    const char *demoName = pzFile ? pzFile : (pCurrentDemo ? pCurrentDemo->zName : NULL);
    if (gDemoRunValidation && !demoName)
        DemoValidationError("No validation demo selected");
    if (pzFile)
    {
        if (interactive)
        {
            int const oldPathSearchMode = pathsearchmode;
            pathsearchmode = 1;
            hPFile = kopen4load(pzFile, 0);
            pathsearchmode = oldPathSearchMode;
        }
        else
            hPFile = kopen4loadfrommod(pzFile, 0);
        if (hPFile == -1)
        {
            if (gDemoRunValidation)
                DemoValidationError("Cannot open validation demo", demoName);
            return false;
        }
    }
    else
    {
        if (!pCurrentDemo)
            return false;
        hPFile = kopen4loadfrommod(pCurrentDemo->zName, 0);
        if (hPFile == -1)
        {
            if (gDemoRunValidation)
                DemoValidationError("Cannot open validation demo", demoName);
            return false;
        }
    }
    int const headerBytes = kread(hPFile, &atf, sizeof(DEMOHEADER));
    if (headerBytes != sizeof(DEMOHEADER))
    {
        if (gDemoRunValidation)
            DemoValidationError("Truncated demo header", demoName);
        Close();
        return false;
    }
#if B_BIG_ENDIAN == 1
    atf.signature = B_LITTLE32(atf.signature);
    atf.nVersion = B_LITTLE16(atf.nVersion);
    atf.nBuild = B_LITTLE32(atf.nBuild);
    atf.nInputCount = B_LITTLE32(atf.nInputCount);
    atf.nNetPlayers = B_LITTLE32(atf.nNetPlayers);
    atf.nMyConnectIndex = B_LITTLE16(atf.nMyConnectIndex);
    atf.nConnectHead = B_LITTLE16(atf.nConnectHead);
    for (int i = 0; i < kInputDemoPlayerSlots; ++i)
        atf.connectPoints[i] = B_LITTLE16(atf.connectPoints[i]);
#endif
    if (gDemoRunValidation)
        DemoValidationCheckHeader(atf, kfilelength(hPFile), demoName);
    if ((atf.signature != 0x1a4d4544 && atf.signature != 0x1a4d4445) || !DemoValidPlayerList(atf))
    {
        Close();
        return false;
    }
    m_bLegacy = atf.signature == 0x1a4d4544;
    int const inputSize = m_bLegacy ? nInputSizeLegacy : nInputSize;
    int const inputOffset = sizeof(DEMOHEADER) + (m_bLegacy ? sizeof(GAMEOPTIONSLEGACY) : sizeof(GAMEOPTIONS));
    if (interactive && (atf.nInputCount <= 0 || atf.nInputCount % atf.nNetPlayers ||
                        int64_t(inputOffset) + int64_t(atf.nInputCount) * inputSize > kfilelength(hPFile)))
    {
        Close();
        return false;
    }
    if (m_bLegacy)
    {
        GAMEOPTIONSLEGACY gameOptions;
        if (BloodVersion != atf.nVersion)
        {
            Close();
            return false;
        }
        int const optionsBytes = kread(hPFile, &gameOptions, sizeof(GAMEOPTIONSLEGACY));
        if (gDemoRunValidation)
        {
            if (optionsBytes != sizeof(GAMEOPTIONSLEGACY))
                DemoValidationError("Truncated game options", demoName);
            if (!memchr(gameOptions.zLevelName, 0, sizeof(gameOptions.zLevelName))
                || !memchr(gameOptions.zLevelSong, 0, sizeof(gameOptions.zLevelSong)))
                DemoValidationError("Unterminated string in game options", demoName);
            if (gameOptions.nGameType != kGameTypeSinglePlayer || unsigned(gameOptions.nDifficulty) > 4)
                DemoValidationError("Invalid game options", demoName);
            // DOS demos may leave these obsolete save-name fields uninitialized.
            // NotBlood also ignores them when reading its validation fixtures.
            gameOptions.szSaveGameName[0] = gameOptions.szUserGameName[0] = 0;
            m_gameOptions = gSingleGameOptions;
        }
        else if (interactive)
        {
            if (optionsBytes != sizeof(GAMEOPTIONSLEGACY) ||
                !memchr(gameOptions.zLevelName, 0, sizeof(gameOptions.zLevelName)) ||
                !memchr(gameOptions.zLevelSong, 0, sizeof(gameOptions.zLevelSong)))
            {
                Close();
                return false;
            }
            gameOptions.szSaveGameName[0] = gameOptions.szUserGameName[0] = 0;
            m_gameOptions = gSingleGameOptions;
        }
        ReadGameOptionsLegacy(m_gameOptions, gameOptions);
    }
    else
    {
        if (BYTEVERSION != atf.nVersion)
        {
            Close();
            return false;
        }
        int const optionsBytes = kread(hPFile, &m_gameOptions, sizeof(GAMEOPTIONS));
        if (interactive && (optionsBytes != sizeof(GAMEOPTIONS) ||
                            !memchr(m_gameOptions.zLevelName, 0, sizeof(m_gameOptions.zLevelName)) ||
                            !memchr(m_gameOptions.szUserMap, 0, sizeof(m_gameOptions.szUserMap))))
        {
            Close();
            return false;
        }
    }
#if B_BIG_ENDIAN == 1
    m_gameOptions.nEpisode = B_LITTLE32(m_gameOptions.nEpisode);
    m_gameOptions.nLevel = B_LITTLE32(m_gameOptions.nLevel);
    m_gameOptions.nTrackNumber = B_LITTLE32(m_gameOptions.nTrackNumber);
    m_gameOptions.nSaveGameSlot = B_LITTLE16(m_gameOptions.nSaveGameSlot);
    m_gameOptions.picEntry = B_LITTLE32(m_gameOptions.picEntry);
    m_gameOptions.uMapCRC = B_LITTLE32(m_gameOptions.uMapCRC);
    m_gameOptions.uGameFlags = B_LITTLE32(m_gameOptions.uGameFlags);
    m_gameOptions.uNetGameFlags = B_LITTLE32(m_gameOptions.uNetGameFlags);
    m_gameOptions.nMonsterRespawnTime = B_LITTLE32(m_gameOptions.nMonsterRespawnTime);
    m_gameOptions.nWeaponRespawnTime = B_LITTLE32(m_gameOptions.nWeaponRespawnTime);
    m_gameOptions.nItemRespawnTime = B_LITTLE32(m_gameOptions.nItemRespawnTime);
    m_gameOptions.nSpecialRespawnTime = B_LITTLE32(m_gameOptions.nSpecialRespawnTime);
#endif
    if (interactive && (!m_gameOptions.zLevelName[0] || Bstrlen(m_gameOptions.zLevelName) > BMAX_PATH - 5 ||
                        unsigned(m_gameOptions.nGameType) > kGameTypeTeams || unsigned(m_gameOptions.nDifficulty) > 4 ||
                        unsigned(m_gameOptions.nEpisode) >= kMaxEpisodes || unsigned(m_gameOptions.nLevel) >= kMaxLevels))
    {
        Close();
        return false;
    }
    at0 = 0;
    at1 = 1;
    if (gDemoRunValidation)
    {
        timerInit(CLOCKTICKSPERSECOND * 500);
        SoundToggle = MusicToggle = 0;
    }
    return 1;
}

void CDemo::ProcessKeys(void)
{
    switch (gInputMode)
    {
    case INPUT_MODE_1:
        gGameMenuMgr.Process();
        break;
    case INPUT_MODE_2:
        gPlayerMsg.ProcessKeys();
        break;
    case INPUT_MODE_0:
    {
        char nKey;
        while ((nKey = keyGetScan()) != 0)
        {
	        char UNUSED(alt) = keystatus[sc_LeftAlt] | keystatus[sc_RightAlt];
	        char UNUSED(ctrl) = keystatus[sc_LeftControl] | keystatus[sc_RightControl];
            switch (nKey)
            {
            case sc_Escape:
                if (!CGameMenuMgr::m_bActive)
                {
                    gGameMenuMgr.Push(&menuMain, -1);
                    at2 = 1;
                }
                break;
            case sc_F12:
                gViewIndex = connectpoint2[gViewIndex];
                if (gViewIndex == -1)
                    gViewIndex = connecthead;
                gView = &gPlayer[gViewIndex];
                break;
            }
        }
        if (!nKey && CONTROL_JoystickEnabled)
        {
            static int32_t joyold = 0;
            int32_t joy = JOYSTICK_GetControllerButtons() == (1 << CONTROLLER_BUTTON_START);
            if (joy && !joyold)
            {
                JOYSTICK_ClearAllButtons();
                if (!CGameMenuMgr::m_bActive)
                {
                    gGameMenuMgr.Push(&menuMain, -1);
                    at2 = 1;
                }
            }
            joyold = joy;
        }
        break;
    default:
        gInputMode = INPUT_MODE_0;
        break;
    }
    }
}

void CDemo::InitPlaybackLevel(bool interactive)
{
    viewResizeView(gViewSize);
    viewSetMessage("");
    gNetPlayers = atf.nNetPlayers;
    atb = atf.nInputCount;
    myconnectindex = atf.nMyConnectIndex;
    connecthead = atf.nConnectHead;
    for (int i = 0; i < kInputDemoPlayerSlots; i++)
        connectpoint2[i] = atf.connectPoints[i];
    for (int i = kInputDemoPlayerSlots; i < kMaxPlayers; i++)
        connectpoint2[i] = -1;

    if (interactive)
    {
        numplayers = gNetPlayers;
        gViewIndex = myconnectindex;
        gMe = gView = &gPlayer[myconnectindex];
    }

    memset(gNetFifoHead, 0, sizeof(gNetFifoHead));
    gNetFifoTail = 0;
    gGameOptions = m_gameOptions;
    if (gDemoRunValidation || interactive)
        gGameOptions.uGameFlags &= ~kGameFlagContinuing;
    gGameOptions.nDifficultyQuantity = gGameOptions.nDifficulty;
    gGameOptions.nDifficultyHealth = gGameOptions.nDifficulty;
    gSkill = gGameOptions.nDifficulty;
    for (int i = 0; i < kInputDemoPlayerSlots; i++)
        playerInit(i, 0);

    // When replaying from the beginning, do not inherit collisions from another run.
    if (gDemoRunValidation || interactive)
        memset(gSpriteHit, 0, sizeof(gSpriteHit));
    if (interactive && gGameOptions.nGameType != kGameTypeSinglePlayer)
    {
        netPrepareCurrentMapSettings();
        gPacketStartGame.userMap = 0;
    }
    StartLevel(&gGameOptions);
    for (int i = 0; i < kInputDemoPlayerSlots; i++)
    {
        gProfile[i].nAutoAim = 1;
        gProfile[i].nWeaponSwitch = 1;
    }
}

void CDemo::Playback(void)
{
    const DEMOVALIDATE *pValidateInfo = NULL;
    CONTROL_BindsEnabled = false;
    ready2send = 0;
    int v4 = 0;
    if (!gDemoRunValidation && !CGameMenuMgr::m_bActive)
    {
        gGameMenuMgr.Push(&menuMain, -1);
        at2 = 1;
    }
    if (gDemoRunValidation)
        gInputMode = INPUT_MODE_1;
    gNetFifoClock = totalclock;
    gViewMode = 3;
_DEMOPLAYBACK:
    pValidateInfo = NULL;
    while (at1 && !gQuitGame)
    {
        if (!gDemoRunValidation)
        {
            discordPresencePump();
            if (discordPresenceHasPendingJoin() || BloodDemoPlayer::isOpen() || netIsDemoPlayback())
            {
                StopPlayback();
                break;
            }
        }
        while (totalclock >= gNetFifoClock && !gQuitGame)
        {
            if (!v4)
            {
                InitPlaybackLevel(false);
                if (gDemoRunValidation)
                {
                    pValidateInfo = pCurrentDemo ? DemoValidationInfo(pCurrentDemo->zName) : NULL;
                    if (!pValidateInfo || atf.nInputCount != pValidateInfo->nInputTicks)
                        DemoValidationError("No matching expected result", pCurrentDemo ? pCurrentDemo->zName : NULL);
                    gProfile[myconnectindex].nAutoAim = pValidateInfo->nAutoAim;
                    LOG_F(INFO, "Validating demo: %s", pCurrentDemo->zName);
                }
            }
            ready2send = 0;
            if (!gDemoRunValidation)
                OSD_DispatchQueued();
            if (!gDemo.at1)
                break;
            if (!gDemoRunValidation)
            {
                ProcessKeys();
                if (!at1 || BloodDemoPlayer::isOpen() || Demo_PlayerOpenPending() || netIsDemoPlayback())
                {
                    StopPlayback();
                    break;
                }
            }
            for (int p = connecthead; p >= 0; p = connectpoint2[p])
            {
                if ((v4&1023) == 0)
                {
                    unsigned int nSize = atb-v4;
                    if (nSize > kInputBufferSize)
                        nSize = kInputBufferSize;
                    if (gDemoRunValidation && handleevents() && quitevent)
                        DemoValidationError("Validation interrupted", pCurrentDemo->zName);
                    if (!ReadInput(nSize))
                    {
                        StopPlayback();
                        break;
                    }
                }
                memcpy(&gFifoInput[gNetFifoHead[p]&255], &at1aa[v4&1023], sizeof(GINPUT));
                gNetFifoHead[p]++;
                v4++;
                if (v4 >= atf.nInputCount)
                {
                    ready2send = 0;
                    if (gDemoRunValidation)
                    {
                        // Upstream baselines are sampled before processing the last input.
                        // Moving these checks after ProcessFrame would invalidate every baseline.
                        auto const *playerSprite = gPlayer[myconnectindex].pSprite;
                        if (!pValidateInfo || !playerSprite || playerSprite->extra <= 0 || playerSprite->extra >= kMaxXSprites)
                            DemoValidationError("Invalid player state", pCurrentDemo->zName);
                        bool invalid = false;
                        if (wrandomseed != pValidateInfo->wrandomseed)
                        {
                            LOG_F(ERROR, "Random seed desync: expected %08X, got %08X", pValidateInfo->wrandomseed, (uint32_t)wrandomseed);
                            invalid = true;
                        }
                        if (playerSprite->x != pValidateInfo->xyz.x || playerSprite->y != pValidateInfo->xyz.y || playerSprite->z != pValidateInfo->xyz.z)
                        {
                            LOG_F(ERROR, "Player position desync: expected (%d, %d, %d), got (%d, %d, %d)",
                                pValidateInfo->xyz.x, pValidateInfo->xyz.y, pValidateInfo->xyz.z,
                                int(playerSprite->x), int(playerSprite->y), int(playerSprite->z));
                            invalid = true;
                        }
                        uint32_t const health = xsprite[playerSprite->extra].health;
                        if (health != pValidateInfo->health)
                        {
                            LOG_F(ERROR, "Player health desync: expected %u, got %u", pValidateInfo->health, health);
                            invalid = true;
                        }
                        if (invalid)
                            DemoValidationError("Demo desync", pCurrentDemo->zName);
                        ++nValidationPassed;
                        nValidationInputs += pValidateInfo->nInputTicks;
                        LOG_F(INFO, "Demo Synced: %s", pCurrentDemo->zName);
                        if (!pCurrentDemo->pNext)
                        {
                            if (nValidationPassed != nDemosFound || nValidationPassed + nValidationSkipped != ARRAY_SSIZE(gDemoValidate))
                                DemoValidationError("Validation suite did not complete");
                            gDemoValidationPassed = true;
                            LOG_F(INFO, "1.21 Validation Successful! (%d passed, %d skipped)", nValidationPassed, nValidationSkipped);
                            LOG_F(INFO, "Total Demo Hours: %02u:%02u", nValidationInputs / (kTicsPerSec * 60 * 60), nValidationInputs / (kTicsPerSec * 60) % 60);
                            gQuitGame = true;
                            break;
                        }
                    }
                    if (nDemosFound > 1)
                    {
                        v4 = 0;
                        Close();
                        NextDemo();
                        gNetFifoClock = totalclock;
                        goto _DEMOPLAYBACK;
                    }
                    else
                    {
                        int const nOffset = sizeof(DEMOHEADER)+(m_bLegacy ? sizeof(GAMEOPTIONSLEGACY) : sizeof(GAMEOPTIONS));
                        klseek(hPFile, nOffset, SEEK_SET);
                        v4 = 0;
                    }
                }
            }
            gNetFifoClock += kTicsPerFrame;
            if (at1 && !gQuitGame)
                ProcessFrame();
            ready2send = 0;
        }
        if (engineFPSLimit())
        {
            if (handleevents() && quitevent)
            {
                if (gDemoRunValidation)
                    DemoValidationError("Validation interrupted", pCurrentDemo ? pCurrentDemo->zName : NULL);
                KB_KeyDown[sc_Escape] = 1;
                quitevent = 0;
            }
            if (!gDemoRunValidation)
                MUSIC_Update();
            viewDrawScreen();
            if (!gDemoRunValidation && gInputMode == INPUT_MODE_1 && CGameMenuMgr::m_bActive)
                gGameMenuMgr.Draw();
            videoNextPage();
        }
        if (TestBitString(gotpic, 2342))
        {
            FireProcess();
            ClearBitString(gotpic, 2342);
        }
    }
    Close();
    if (gDemoRunValidation && !gDemoValidationPassed)
        DemoValidationError("Validation stopped before the suite completed");
}

namespace
{
// Custom map recordings retain their episode/level indices, even when the map
// was only registered for the recorder's session. Preserve those indices without
// permanently changing the viewer's episode list or appending a map on rewind.
class DemoLevelOverride
{
public:
    void set(const GAMEOPTIONS &options)
    {
        restore();

        EPISODEINFO &episode = gEpisodeInfo[options.nEpisode];
        LEVELINFO &level = episode.levelsInfo[options.nLevel];
        if (!Bstrcasecmp(level.Filename, options.zLevelName) && options.nLevel < episode.nLevels && options.nEpisode < gEpisodeCount)
            return;

        m_episode = &episode;
        m_level = &level;
        m_savedLevel = level;
        m_levelCount = episode.nLevels;
        m_episodeCount = gEpisodeCount;

        if (Bstrcasecmp(level.Filename, options.zLevelName))
        {
            char definition[BMAX_PATH];
            Bstrncpyz(definition, options.zLevelName, sizeof(definition));
            ChangeExtension(definition, ".DEF");
            IniFile metadata(definition);
            level = {};
            Bstrncpyz(level.Filename, options.zLevelName, sizeof(level.Filename));
            levelLoadMapInfo(&metadata, &level, nullptr);
            level.SongId = metadata.GetKeyInt(nullptr, "Track", options.nTrackNumber);
            if (!metadata.KeyExists(nullptr, "Song") && memchr(options.zLevelSong, 0, sizeof(options.zLevelSong)))
                Bstrncpyz(level.Song, options.zLevelSong, sizeof(level.Song));
        }

        episode.nLevels = max(episode.nLevels, options.nLevel + 1);
        gEpisodeCount = max(gEpisodeCount, options.nEpisode + 1);
    }

    void restore()
    {
        if (!m_level)
            return;
        *m_level = m_savedLevel;
        m_episode->nLevels = m_levelCount;
        gEpisodeCount = m_episodeCount;
        m_level = nullptr;
    }

private:
    EPISODEINFO *m_episode = nullptr;
    LEVELINFO *m_level = nullptr;
    LEVELINFO m_savedLevel;
    int m_levelCount, m_episodeCount;
};
}

void CDemo::PlayPlayer(void)
{
    PROFILE savedProfiles[kInputDemoPlayerSlots];
    Bmemcpy(savedProfiles, gProfile, sizeof(savedProfiles));
    PKT_STARTGAME const savedNetworkOptions = gPacketStartGame;
    DemoLevelOverride levelOverride;
    CONTROL_BindsEnabled = false;
    ready2send = 0;

    auto restartLevel = [this]() {
        gDemoPlayer.currentTick = 0;
        gViewMode = 3;
        InitPlaybackLevel(true);
        ready2send = 0;
        if (gQuitGame)
        {
            gQuitGame = false;
            gDemoPlayer.error = "The demo's level could not be loaded.";
            StopPlayback();
        }
        Demo_ResetPlayerClock();
    };

    while (!gQuitGame && !gStartNewGame && !netIsLive() && !gDemoPlayer.closing)
    {
        if (Demo_PlayerOpenPending())
        {
            Close();
            bool const opened = SetupPlayback(gDemoPlayer.pendingFile, true);
            gDemoPlayer.pendingFile[0] = '\0';
            gDemoPlayer.active = opened;
            if (!opened)
            {
                gDemoPlayer.error = "Could not open demo. Check the game data and file format.";
                break;
            }
            levelOverride.set(m_gameOptions);
            gDemoPlayer.totalTicks = atf.nInputCount / atf.nNetPlayers;
            gDemoPlayer.goalTick = -1;
            gDemoPlayer.speedPercent = 100;
            gDemoPlayer.paused = false;
            restartLevel();
        }
        if (!at1)
            break;

        discordPresencePump();
        if (discordPresenceHasPendingJoin())
            break;

        if (gDemoPlayer.goalTick >= 0 && gDemoPlayer.goalTick < gDemoPlayer.currentTick)
        {
            int const inputOffset = sizeof(DEMOHEADER) + (m_bLegacy ? sizeof(GAMEOPTIONSLEGACY) : sizeof(GAMEOPTIONS));
            if (klseek(hPFile, inputOffset, SEEK_SET) != inputOffset)
            {
                gDemoPlayer.error = "Could not rewind demo.";
                break;
            }
            restartLevel();
            if (!at1)
                break;
        }

        if (gDemoPlayer.goalTick == gDemoPlayer.currentTick)
            gDemoPlayer.goalTick = -1;

        bool const seeking = gDemoPlayer.goalTick >= 0;
        double const now = timerGetFractionalTicks();
        if (!gDemoPlayer.paused && !seeking && gDemoPlayer.currentTick < gDemoPlayer.totalTicks)
            gDemoPlayer.pendingTicks += clamp(now - gDemoPlayer.lastUpdate, 0., 250.) * kTicsPerSec * gDemoPlayer.speedPercent / 100000.;
        gDemoPlayer.lastUpdate = now;

        // Give the menu and event pump a turn during long seeks.
        for (int ticks = 0; ticks < 128 && !gQuitGame && !gStartNewGame && at1 && gDemoPlayer.currentTick < gDemoPlayer.totalTicks; ++ticks)
        {
            if (seeking ? gDemoPlayer.currentTick >= gDemoPlayer.goalTick : gDemoPlayer.paused || gDemoPlayer.pendingTicks < 1)
                break;

            int input = gDemoPlayer.currentTick * atf.nNetPlayers;
            for (int player = connecthead; player >= 0; player = connectpoint2[player], ++input)
            {
                int const index = input & (kInputBufferSize - 1);
                if (!index && !ReadInput(min(atf.nInputCount - input, kInputBufferSize)))
                {
                    gDemoPlayer.error = "The demo inputs could not be read.";
                    StopPlayback();
                    break;
                }

                auto &frameInput = gFifoInput[gNetFifoHead[player] & 255][player];
                frameInput = at1aa[index];
                frameInput.keyFlags.quit = 0;
                gNetFifoHead[player]++;
            }
            if (!at1)
                break;

            if (!seeking)
                gDemoPlayer.pendingTicks -= 1;
            totalclock = gFrameClock;
            gNetFifoClock = gFrameClock + kTicsPerFrame;
            int32_t const soundToggle = SoundToggle;
            if (seeking)
                SoundToggle = 0;
            ProcessFrame();
            SoundToggle = soundToggle;
            ready2send = 0;
            gDemoPlayer.currentTick++;
        }
        if (!at1 || gQuitGame || gStartNewGame || netIsLive() || gDemoPlayer.closing)
            break;

        if (gDemoPlayer.goalTick == gDemoPlayer.currentTick)
        {
            gDemoPlayer.goalTick = -1;
            Demo_ResetPlayerClock();
        }
        if (gDemoPlayer.currentTick == gDemoPlayer.totalTicks && !gDemoPlayer.paused)
        {
            gDemoPlayer.paused = true;
            Demo_SilenceEffects();
        }

        if (engineFPSLimit())
        {
            if (handleevents() && quitevent)
            {
                KB_KeyDown[sc_Escape] = 1;
                quitevent = 0;
            }
            gNetFifoClock = gFrameClock;
            bool const still = gDemoPlayer.paused || gDemoPlayer.goalTick >= 0 || !gDemoPlayer.currentTick;
            gInterpolate = still ? 65536 : int(clamp(gDemoPlayer.pendingTicks, 0., 1.) * 65536);
            totalclock = gNetFifoClock - kTicsPerFrame + ClockTicks::fromScale16(int64_t(gInterpolate) * kTicsPerFrame);

            OSD_DispatchQueued();
            if (!gQuitGame && at1 && !netIsLive())
                ProcessKeys();
            if (at1 && !gQuitGame && !netIsLive() && !gDemoPlayer.closing)
            {
                MUSIC_Update();
                viewDrawScreen();
                if (CGameMenuMgr::m_bActive)
                    gGameMenuMgr.Draw();
                videoNextPage();
            }
        }
        if (TestBitString(gotpic, 2342))
        {
            FireProcess();
            ClearBitString(gotpic, 2342);
        }
    }

    Close();
    levelOverride.restore();
    gDemoPlayer.active = gDemoPlayer.closing = false;
    if (!netIsLive())
    {
        Bmemcpy(gProfile, savedProfiles, sizeof(savedProfiles));
        gPacketStartGame = savedNetworkOptions;
        if (!gQuitGame && !gStartNewGame)
            DemoPlayerResetTitleWorld();
    }
}

void CDemo::StopPlayback(void)
{
    at1 = 0;
}

void CDemo::LoadDemoInfo(void)
{
    if (gDemoRunValidation)
    {
        gDemoValidationPassed = false;
        nValidationPassed = nValidationSkipped = 0;
        nValidationInputs = 0;
        nDemosFound = 0;
        auto pDemo = &pFirstDemo;
        int const oldSearchMode = pathsearchmode;
        pathsearchmode = 0;
        auto const pList = klistpath("/validatedemos/", "*.dem", BUILDVFS_FIND_FILE);
        const char *demoNames[ARRAY_SIZE(gDemoValidate)] = {};
        for (auto it = pList; it; it = it->next)
        {
            char name[BMAX_PATH];
            Bsnprintf(name, sizeof(name), "/validatedemos/%s", it->name);
            auto const *info = DemoValidationInfo(name);
            if (!info)
                DemoValidationError("No expected result for demo", name);
            size_t const index = info - gDemoValidate;
            if (demoNames[index])
                DemoValidationError("Duplicate validation demo", name);
            demoNames[index] = it->name;
        }
        // Build the chain in baseline order, and require every non-excluded case.
        // A partial or empty archive must never report a successful validation.
        for (size_t index = 0; index < ARRAY_SIZE(gDemoValidate); ++index)
        {
            auto const &info = gDemoValidate[index];
            if (auto const reason = DemoValidationSkipReason(info.zName))
            {
                LOG_F(INFO, "Demo Skipped: %s (%s)", info.zName, reason);
                ++nValidationSkipped;
                continue;
            }
            if (!demoNames[index])
                DemoValidationError("Required validation demo missing", info.zName);
            char name[BMAX_PATH];
            Bsnprintf(name, sizeof(name), "/validatedemos/%s", demoNames[index]);
            int const file = kopen4loadfrommod(name, 0);
            if (file == -1)
                DemoValidationError("Cannot open validation demo", name);
            DEMOHEADER header;
            if (kread(file, &header, sizeof(header)) != sizeof(header))
                DemoValidationError("Truncated demo header", name);
            header.signature = B_LITTLE32(header.signature);
            header.nVersion = B_LITTLE16(header.nVersion);
            header.nInputCount = B_LITTLE32(header.nInputCount);
            header.nNetPlayers = B_LITTLE32(header.nNetPlayers);
            header.nMyConnectIndex = B_LITTLE16(header.nMyConnectIndex);
            header.nConnectHead = B_LITTLE16(header.nConnectHead);
            header.connectPoints[0] = B_LITTLE16(header.connectPoints[0]);
            DemoValidationCheckHeader(header, kfilelength(file), name);
            kclose(file);
            *pDemo = new DEMOCHAIN;
            (*pDemo)->pNext = NULL;
            Bstrncpy((*pDemo)->zName, name, BMAX_PATH);
            pDemo = &(*pDemo)->pNext;
            ++nDemosFound;
        }
        klistfree(pList);
        pathsearchmode = oldSearchMode;
        pCurrentDemo = pFirstDemo;
        if (!nDemosFound)
            DemoValidationError("No validation demos found");
        LOG_F(INFO, "1.21 Validation Suite: %d demos, %d compiler exclusions", nDemosFound, nValidationSkipped);
        return;
    }
    auto pDemo = &pFirstDemo;
    const int opsm = pathsearchmode;
    nDemosFound = 0;
    pathsearchmode = 0;
    char zFN[BMAX_PATH];
    Bsnprintf(zFN, BMAX_PATH, "%s*.dem", BloodIniPre);
    auto pList = klistpath("/", zFN, BUILDVFS_FIND_FILE);
    auto pIterator = pList;
    while (pIterator != NULL)
    {
        int hFile = kopen4loadfrommod(pIterator->name, 0);
        if (hFile == -1)
            ThrowError("Error loading demo file header.");
        kread(hFile, &atf, sizeof(atf));
        kclose(hFile);
#if B_BIG_ENDIAN == 1
        atf.signature = B_LITTLE32(atf.signature);
        atf.nVersion = B_LITTLE16(atf.nVersion);
#endif
        if ((atf.signature == 0x1a4d4544 /* '\x1aMED' */&& atf.nVersion == BloodVersion)
            || (atf.signature == 0x1a4d4445 /* '\x1aMDE' */ && atf.nVersion == BYTEVERSION))
        {
            *pDemo = new DEMOCHAIN;
            (*pDemo)->pNext = NULL;
            Bstrncpy((*pDemo)->zName, pIterator->name, BMAX_PATH);
            nDemosFound++;
            pDemo = &(*pDemo)->pNext;
        }
        pIterator = pIterator->next;
    }
    klistfree(pList);
    pathsearchmode = opsm;
    pCurrentDemo = pFirstDemo;
}

bool CDemo::VanillaDemo(void)
{
    return at1 && m_bLegacy;
}

void CDemo::NextDemo(void)
{
    pCurrentDemo = pCurrentDemo->pNext ? pCurrentDemo->pNext : pFirstDemo;
    SetupPlayback(NULL);
}

void CDemo::FlushInput(int nCount)
{
    char pBuffer[nInputSize*kInputBufferSize];
    BitWriter bitWriter(pBuffer, sizeof(pBuffer));
    for (int i = 0; i < nCount; i++)
    {
        GINPUT *pInput = &at1aa[i];
        bitWriter.writeBit(pInput->syncFlags.buttonChange);
        bitWriter.writeBit(pInput->syncFlags.keyChange);
        bitWriter.writeBit(pInput->syncFlags.useChange);
        bitWriter.writeBit(pInput->syncFlags.weaponChange);
        bitWriter.writeBit(pInput->syncFlags.mlookChange);
        bitWriter.writeBit(pInput->syncFlags.run);
        bitWriter.write(pInput->forward, 16);
        bitWriter.write(pInput->q16turn, 32);
        bitWriter.write(pInput->strafe, 16);
        bitWriter.writeBit(pInput->buttonFlags.jump);
        bitWriter.writeBit(pInput->buttonFlags.crouch);
        bitWriter.writeBit(pInput->buttonFlags.shoot);
        bitWriter.writeBit(pInput->buttonFlags.shoot2);
        bitWriter.writeBit(pInput->buttonFlags.lookUp);
        bitWriter.writeBit(pInput->buttonFlags.lookDown);
        bitWriter.writeBit(pInput->keyFlags.action);
        bitWriter.writeBit(pInput->keyFlags.jab);
        bitWriter.writeBit(pInput->keyFlags.prevItem);
        bitWriter.writeBit(pInput->keyFlags.nextItem);
        bitWriter.writeBit(pInput->keyFlags.useItem);
        bitWriter.writeBit(pInput->keyFlags.prevWeapon);
        bitWriter.writeBit(pInput->keyFlags.nextWeapon);
        bitWriter.writeBit(pInput->keyFlags.holsterWeapon);
        bitWriter.writeBit(pInput->keyFlags.lookCenter);
        bitWriter.writeBit(pInput->keyFlags.lookLeft);
        bitWriter.writeBit(pInput->keyFlags.lookRight);
        bitWriter.writeBit(pInput->keyFlags.spin180);
        bitWriter.writeBit(pInput->keyFlags.pause);
        bitWriter.writeBit(pInput->keyFlags.quit);
        bitWriter.writeBit(pInput->keyFlags.restart);
        bitWriter.writeBit(pInput->useFlags.useBeastVision);
        bitWriter.writeBit(pInput->useFlags.useCrystalBall);
        bitWriter.writeBit(pInput->useFlags.useJumpBoots);
        bitWriter.writeBit(pInput->useFlags.useMedKit);
        bitWriter.write(pInput->newWeapon, 8);
        bitWriter.write(pInput->q16mlook, 32);
        // Use the final padding bit to keep the 17-byte input layout compatible.
        bitWriter.writeBit(pInput->keyFlags.lastWeapon);
    }
    fwrite(pBuffer, 1, nInputSize*nCount, hRFile);
}

bool CDemo::ReadInput(int nCount)
{
    if (m_bLegacy)
    {
        char pBuffer[nInputSizeLegacy*kInputBufferSize];
        int const inputBytes = kread(hPFile, pBuffer, nInputSizeLegacy*nCount);
        if (inputBytes != nInputSizeLegacy*nCount)
        {
            if (gDemoRunValidation)
                DemoValidationError("Truncated demo inputs", pCurrentDemo ? pCurrentDemo->zName : NULL);
            return false;
        }
        BitReader bitReader(pBuffer, sizeof(pBuffer));
        memset(at1aa, 0, nCount * sizeof(GINPUT));
        for (int i = 0; i < nCount; i++)
        {
            GINPUT *pInput = &at1aa[i];
            pInput->syncFlags.buttonChange = bitReader.readBit();
            pInput->syncFlags.keyChange = bitReader.readBit();
            pInput->syncFlags.useChange = bitReader.readBit();
            pInput->syncFlags.weaponChange = bitReader.readBit();
            pInput->syncFlags.mlookChange = bitReader.readBit();
            pInput->syncFlags.run = bitReader.readBit();
            bitReader.skipBits(26);
            pInput->forward = bitReader.readSigned(8) << 8;
            pInput->q16turn = fix16_from_int(bitReader.readSigned(16)) >> 2;
            pInput->strafe = bitReader.readSigned(8) << 8;
            pInput->buttonFlags.jump = bitReader.readBit();
            pInput->buttonFlags.crouch = bitReader.readBit();
            pInput->buttonFlags.shoot = bitReader.readBit();
            pInput->buttonFlags.shoot2 = bitReader.readBit();
            pInput->buttonFlags.lookUp = bitReader.readBit();
            pInput->buttonFlags.lookDown = bitReader.readBit();
            bitReader.skipBits(26);
            pInput->keyFlags.action = bitReader.readBit();
            pInput->keyFlags.jab = bitReader.readBit();
            pInput->keyFlags.prevItem = bitReader.readBit();
            pInput->keyFlags.nextItem = bitReader.readBit();
            pInput->keyFlags.useItem = bitReader.readBit();
            pInput->keyFlags.prevWeapon = bitReader.readBit();
            pInput->keyFlags.nextWeapon = bitReader.readBit();
            pInput->keyFlags.holsterWeapon = bitReader.readBit();
            pInput->keyFlags.lookCenter = bitReader.readBit();
            pInput->keyFlags.lookLeft = bitReader.readBit();
            pInput->keyFlags.lookRight = bitReader.readBit();
            pInput->keyFlags.spin180 = bitReader.readBit();
            pInput->keyFlags.pause = bitReader.readBit();
            pInput->keyFlags.quit = bitReader.readBit();
            pInput->keyFlags.restart = bitReader.readBit();
            pInput->keyFlags.lastWeapon = 0;
            bitReader.skipBits(17);
            pInput->useFlags.useBeastVision = bitReader.readBit();
            pInput->useFlags.useCrystalBall = bitReader.readBit();
            pInput->useFlags.useJumpBoots = bitReader.readBit();
            pInput->useFlags.useMedKit = bitReader.readBit();
            bitReader.skipBits(28);
            pInput->newWeapon = bitReader.readUnsigned(8);
            int mlook = bitReader.readSigned(8);
            pInput->q16mlook = fix16_from_int(mlook / 4);
        }
    }
    else
    {
        char pBuffer[nInputSize*kInputBufferSize];
        if (kread(hPFile, pBuffer, nInputSize*nCount) != nInputSize*nCount)
            return false;
        BitReader bitReader(pBuffer, sizeof(pBuffer));
        memset(at1aa, 0, nCount * sizeof(GINPUT));
        for (int i = 0; i < nCount; i++)
        {
            GINPUT *pInput = &at1aa[i];
            pInput->syncFlags.buttonChange = bitReader.readBit();
            pInput->syncFlags.keyChange = bitReader.readBit();
            pInput->syncFlags.useChange = bitReader.readBit();
            pInput->syncFlags.weaponChange = bitReader.readBit();
            pInput->syncFlags.mlookChange = bitReader.readBit();
            pInput->syncFlags.run = bitReader.readBit();
            pInput->forward = bitReader.readSigned(16);
            pInput->q16turn = bitReader.readSigned(32);
            pInput->strafe = bitReader.readSigned(16);
            pInput->buttonFlags.jump = bitReader.readBit();
            pInput->buttonFlags.crouch = bitReader.readBit();
            pInput->buttonFlags.shoot = bitReader.readBit();
            pInput->buttonFlags.shoot2 = bitReader.readBit();
            pInput->buttonFlags.lookUp = bitReader.readBit();
            pInput->buttonFlags.lookDown = bitReader.readBit();
            pInput->keyFlags.action = bitReader.readBit();
            pInput->keyFlags.jab = bitReader.readBit();
            pInput->keyFlags.prevItem = bitReader.readBit();
            pInput->keyFlags.nextItem = bitReader.readBit();
            pInput->keyFlags.useItem = bitReader.readBit();
            pInput->keyFlags.prevWeapon = bitReader.readBit();
            pInput->keyFlags.nextWeapon = bitReader.readBit();
            pInput->keyFlags.holsterWeapon = bitReader.readBit();
            pInput->keyFlags.lookCenter = bitReader.readBit();
            pInput->keyFlags.lookLeft = bitReader.readBit();
            pInput->keyFlags.lookRight = bitReader.readBit();
            pInput->keyFlags.spin180 = bitReader.readBit();
            pInput->keyFlags.pause = bitReader.readBit();
            pInput->keyFlags.quit = bitReader.readBit();
            pInput->keyFlags.restart = bitReader.readBit();
            pInput->useFlags.useBeastVision = bitReader.readBit();
            pInput->useFlags.useCrystalBall = bitReader.readBit();
            pInput->useFlags.useJumpBoots = bitReader.readBit();
            pInput->useFlags.useMedKit = bitReader.readBit();
            pInput->newWeapon = bitReader.readUnsigned(8);
            pInput->q16mlook = bitReader.readSigned(32);
            pInput->keyFlags.lastWeapon = bitReader.readBit();
        }
    }
    return true;
}
