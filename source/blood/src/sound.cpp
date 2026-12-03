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
#include "build.h"
#include "compat.h"
#include "music.h"
#include "fx_man.h"
#include "al_midi.h"
#include "common_game.h"
#include "config.h"
#include "levels.h"
#include "resource.h"
#include "sound.h"
#include "netevents.h"
#include "renderlayer.h"


int32_t SoundToggle;
int32_t MusicToggle;
int32_t CDAudioToggle;
int32_t FXVolume;
int32_t MusicVolume;
int32_t CDVolume;
int32_t NumVoices;
int32_t NumChannels;
int32_t NumBits;
int32_t MixRate;
#ifdef ASS_REVERSESTEREO
int32_t ReverseStereo;
#endif
int32_t MusicDevice;
char gOggMusicFolder[BMAX_PATH];
static bool gMidiDeviceInitialized;

Resource gSoundRes;

bool sndActive = false;

int soundRates[13] = {
    11025,
    11025,
    11025,
    11025,
    11025,
    22050,
    22050,
    22050,
    22050,
    44100,
    44100,
    44100,
    44100,
};
#define kChannelMax 32

int sndGetRate(int format)
{
    if (format < 13)
        return soundRates[format];
    return 11025;
}

SAMPLE2D Channel[kChannelMax];

SAMPLE2D * FindChannel(void)
{
    for (int i = kChannelMax - 1; i >= 0; i--)
        if (Channel[i].at5 == 0) return &Channel[i];
    consoleSysMsg("No free channel available for sample");
    //ThrowError("No free channel available for sample");
    return NULL;
}

DICTNODE *hSong;
char *pSongPtr;
int nSongSize;
bool bWaveMusic;
int nWaveMusicHandle;

static constexpr size_t kSongBufferAlignment = 16;
static constexpr char kMidiHeader[] = "MThd";
static constexpr char kOggHeader[] = "OggS";
static constexpr char kOggExtension[] = ".ogg";

enum SongPlaybackResult
{
    kSongPlayed,
    kSongUnspecified,
    kSongOpenError,
    kSongInvalidSize,
    kSongReadError,
    kSongPlaybackError,
};

static int32_t sndPlayDigitalSong(char *song, int32_t songSize, bool loop)
{
    const int32_t handle = FX_Play(song, songSize, loop ? FX_LOOP : FX_ONESHOT, 0, 0,
                                   MusicVolume, MusicVolume, MusicVolume, FX_MUSIC_PRIORITY, fix16_one,
                                   (intptr_t)&nWaveMusicHandle);
    if (handle <= FX_Ok)
    {
        ALIGNED_FREE_AND_NULL(song);
        return kSongPlaybackError;
    }

    sndStopSong();
    nWaveMusicHandle = handle;
    bWaveMusic = true;
    pSongPtr = song;
    nSongSize = songSize;
    return kSongPlayed;
}

static buildvfs_FILE sndOpenOggSong(const char *songName, size_t stemLength)
{
    if (!gOggMusicFolder[0] || stemLength == 0 || stemLength + sizeof(kOggExtension) > BMAX_PATH)
        return nullptr;

    char filename[BMAX_PATH];
    Bmemcpy(filename, songName, stemLength);
    Bmemcpy(filename + stemLength, kOggExtension, sizeof(kOggExtension));
    char path[BMAX_PATH * 2];

#ifndef USE_PHYSFS
    auto directory = Bopendir(gOggMusicFolder);
    if (!directory)
        return nullptr;

    // Keep the actual case of the recording on case-sensitive filesystems.
    path[0] = '\0';
    while (const auto entry = Breaddir(directory))
    {
        if ((entry->mode & S_IFMT) != BS_IFREG || Bstrcasecmp(entry->name, filename) != 0)
            continue;

        const bool exact = Bstrcmp(entry->name, filename) == 0;
        if (exact || !path[0])
            Bsnprintf(path, sizeof(path), "%s/%s", gOggMusicFolder, entry->name);
        if (exact)
            break;
    }
    Bclosedir(directory);
    if (!path[0])
        return nullptr;
#else
    Bsnprintf(path, sizeof(path), "%s/%s", gOggMusicFolder, filename);
#endif

    return buildvfs_fopen_read(path);
}

static int32_t sndPlayOggSong(const char *songName, size_t stemLength, bool loop)
{
    auto const file = sndOpenOggSong(songName, stemLength);
    if (!file)
    {
        OSD_Printf(OSD_ERROR "sndPlaySong(): can't find an OGG recording for \"%s\" in \"%s\".\n",
                   songName, gOggMusicFolder);
        return kSongOpenError;
    }

    const auto length = buildvfs_flength(file);
    if (length < static_cast<int64_t>(sizeof(kOggHeader) - 1) || length > INT32_MAX)
    {
        buildvfs_fclose(file);
        OSD_Printf(OSD_ERROR "sndPlaySong(): invalid OGG file length for \"%s\".\n", songName);
        return kSongInvalidSize;
    }

    const auto songSize = static_cast<int32_t>(length);
    auto song = static_cast<char *>(Xaligned_alloc(kSongBufferAlignment, songSize));
    const auto bytesRead = buildvfs_fread(song, 1, songSize, file);
    buildvfs_fclose(file);
    if (bytesRead != static_cast<size_t>(songSize) || Bmemcmp(song, kOggHeader, sizeof(kOggHeader) - 1) != 0)
    {
        ALIGNED_FREE_AND_NULL(song);
        OSD_Printf(OSD_ERROR "sndPlaySong(): invalid OGG recording for \"%s\".\n", songName);
        return kSongReadError;
    }

    const auto result = sndPlayDigitalSong(song, songSize, loop);
    if (result != kSongPlayed)
        OSD_Printf(OSD_ERROR "sndPlaySong(): can't play OGG recording for \"%s\": %s\n",
                   songName, FX_ErrorString(FX_ErrorCode));
    return result;
}

int sndPlaySong(const char *songName, bool bLoop)
{
    if (!MusicToggle)
        return kSongPlayed;
    if (!songName || strlen(songName) == 0)
        return kSongUnspecified;

    const bool useOgg = MusicDevice == kMusicDeviceOgg;
    if (useOgg)
    {
        const char *baseName = songName;
        for (auto current = songName; *current; ++current)
            if (*current == '/' || *current == '\\')
                baseName = current + 1;

        const char *extension = Bstrrchr(baseName, '.');
        if (!extension || !Bstrcasecmp(extension, ".mid") || !Bstrcasecmp(extension, ".midi"))
        {
            const auto stemLength = extension ? static_cast<size_t>(extension - baseName) : Bstrlen(baseName);
            return sndPlayOggSong(baseName, stemLength, bLoop);
        }
    }

    int32_t fp = S_OpenAudio(songName, 0, 1);
    if (EDUKE32_PREDICT_FALSE(fp < 0))
    {
        if (useOgg || !gMidiDeviceInitialized)
            return kSongOpenError;

        hSong = gSoundRes.Lookup(songName, "MID");
        if (!hSong)
        {
            OSD_Printf(OSD_ERROR "sndPlaySong(): error: can't open \"%s\" for playback!\n", songName);
            return kSongOpenError;
        }
        int nNewSongSize = hSong->size;
        char *pNewSongPtr = (char *)Xaligned_alloc(kSongBufferAlignment, nNewSongSize);
        gSoundRes.Load(hSong, pNewSongPtr);
        MUSIC_SetVolume(MusicVolume);
        int32_t retval = MUSIC_PlaySong(pNewSongPtr, nNewSongSize, bLoop);

        if (retval != MUSIC_Ok)
        {
            ALIGNED_FREE_AND_NULL(pNewSongPtr);
            return kSongPlaybackError;
        }

        if (bWaveMusic && nWaveMusicHandle >= 0)
        {
            FX_StopSound(nWaveMusicHandle);
            nWaveMusicHandle = -1;
        }

        bWaveMusic = false;
        ALIGNED_FREE_AND_NULL(pSongPtr);
        pSongPtr = pNewSongPtr;
        nSongSize = nNewSongSize;
        return kSongPlayed;
    }

    int32_t nSongLen = kfilelength(fp);

    if (EDUKE32_PREDICT_FALSE(nSongLen < static_cast<int32_t>(sizeof(kMidiHeader) - 1)))
    {
        OSD_Printf(OSD_ERROR "sndPlaySong(): error: empty music file \"%s\"\n", songName);
        kclose(fp);
        return kSongInvalidSize;
    }

    char * pNewSongPtr = (char *)Xaligned_alloc(kSongBufferAlignment, nSongLen);
    int nNewSongSize = kread(fp, pNewSongPtr, nSongLen);

    if (EDUKE32_PREDICT_FALSE(nNewSongSize != nSongLen))
    {
        OSD_Printf(OSD_ERROR "sndPlaySong(): error: read %d bytes from \"%s\", expected %d\n",
            nNewSongSize, songName, nSongLen);
        kclose(fp);
        ALIGNED_FREE_AND_NULL(pNewSongPtr);
        return kSongReadError;
    }

    kclose(fp);

    if (Bmemcmp(pNewSongPtr, kMidiHeader, sizeof(kMidiHeader) - 1) != 0)
        return sndPlayDigitalSong(pNewSongPtr, nNewSongSize, bLoop);

    if (useOgg || !gMidiDeviceInitialized || MUSIC_PlaySong(pNewSongPtr, nNewSongSize, bLoop) != MUSIC_Ok)
    {
        ALIGNED_FREE_AND_NULL(pNewSongPtr);
        return kSongPlaybackError;
    }

    if (bWaveMusic && nWaveMusicHandle >= 0)
    {
        FX_StopSound(nWaveMusicHandle);
        nWaveMusicHandle = -1;
    }

    bWaveMusic = false;
    ALIGNED_FREE_AND_NULL(pSongPtr);
    pSongPtr = pNewSongPtr;
    nSongSize = nNewSongSize;
    return kSongPlayed;
}

bool sndIsSongPlaying(void)
{
    //return MUSIC_SongPlaying();
    return false;
}

void sndFadeSong(int nTime)
{
    UNREFERENCED_PARAMETER(nTime);
    // NUKE-TODO:
    //if (MusicDevice == -1)
    //    return;
    //if (gEightyTwoFifty && sndMultiPlayer)
    //    return;
    //MUSIC_FadeVolume(0, nTime);
    if (bWaveMusic && nWaveMusicHandle >= 0)
    {
        FX_StopSound(nWaveMusicHandle);
        nWaveMusicHandle = -1;
        bWaveMusic = false;
    }
    // MUSIC_SetVolume(0);
    if (gMidiDeviceInitialized)
        MUSIC_StopSong();
}

void sndSetMusicVolume(int nVolume)
{
    MusicVolume = nVolume;
    if (bWaveMusic && nWaveMusicHandle >= 0)
        FX_SetPan(nWaveMusicHandle, nVolume, nVolume, nVolume);
    if (gMidiDeviceInitialized)
        MUSIC_SetVolume(nVolume);
}

void sndSetFXVolume(int nVolume)
{
    FXVolume = nVolume;
    FX_SetVolume(nVolume);
}

void sndStopSong(void)
{
    if (bWaveMusic && nWaveMusicHandle >= 0)
    {
        FX_StopSound(nWaveMusicHandle);
        nWaveMusicHandle = -1;
        bWaveMusic = false;
    }

    if (gMidiDeviceInitialized)
        MUSIC_StopSong();

    ALIGNED_FREE_AND_NULL(pSongPtr);
    nSongSize = 0;
}

void SoundCallback(intptr_t val)
{
    int *phVoice = (int*)val;
    *phVoice = 0;
}

void sndKillSound(SAMPLE2D *pChannel);

void sndStartSample(const char *pzSound, int nVolume, int nChannel)
{
    netSoundSample(NetSoundKind::NamedSample, -1, pzSound, nVolume, nChannel);
    if (!SoundToggle)
        return;
    if (!strlen(pzSound))
        return;
    dassert(nChannel >= -1 && nChannel < kChannelMax);
    SAMPLE2D *pChannel;
    if (nChannel == -1)
        pChannel = FindChannel();
    else
        pChannel = &Channel[nChannel];
    if (pChannel->hVoice > 0)
        sndKillSound(pChannel);
    pChannel->at5 = gSoundRes.Lookup(pzSound, "RAW");
    if (!pChannel->at5)
        return;
    int nSize = pChannel->at5->size;
    char *pData = (char*)gSoundRes.Lock(pChannel->at5);
    pChannel->hVoice = FX_PlayRaw(pData, nSize, sndGetRate(1), 0, nVolume, nVolume, nVolume, nVolume, fix16_one, (intptr_t)&pChannel->hVoice);
}

void sndStartSample(unsigned int nSound, int nVolume, int nChannel, bool bLoop)
{
    netSoundSample(NetSoundKind::Sample, int(nSound), nullptr, nVolume, nChannel, bLoop);
    if (!SoundToggle)
        return;
    dassert(nChannel >= -1 && nChannel < kChannelMax);
    DICTNODE *hSfx = gSoundRes.Lookup(nSound, "SFX");
    if (!hSfx)
        return;
    SFX *pEffect = (SFX*)gSoundRes.Lock(hSfx);
    dassert(pEffect != NULL);
    SAMPLE2D *pChannel;
    if (nChannel == -1)
        pChannel = FindChannel();
    else
        pChannel = &Channel[nChannel];
    if (pChannel->hVoice > 0)
        sndKillSound(pChannel);
    pChannel->at5 = gSoundRes.Lookup(pEffect->rawName, "RAW");
    if (!pChannel->at5)
        return;
    if (nVolume < 0)
        nVolume = pEffect->relVol;
    nVolume *= 80;
    nVolume = clamp(nVolume, 0, 255); // clamp to range that audiolib accepts
    int nSize = pChannel->at5->size;
    int nLoopEnd = nSize - 1;
    if (nLoopEnd < 0)
        nLoopEnd = 0;
    if (nSize <= 0)
        return;
    char *pData = (char*)gSoundRes.Lock(pChannel->at5);
    if (nChannel < 0)
        bLoop = false;
    if (bLoop)
    {
        pChannel->hVoice = FX_PlayLoopedRaw(pData, nSize, pData + pEffect->loopStart, pData + nLoopEnd, sndGetRate(pEffect->format),
            0, nVolume, nVolume, nVolume, nVolume, fix16_one, (intptr_t)&pChannel->hVoice);
        pChannel->at4 |= 1;
    }
    else
    {
        pChannel->hVoice = FX_PlayRaw(pData, nSize, sndGetRate(pEffect->format), 0, nVolume, nVolume, nVolume, nVolume, fix16_one, (intptr_t)&pChannel->hVoice);
        pChannel->at4 &= ~1;
    }
}

void sndStartWavID(unsigned int nSound, int nVolume, int nChannel)
{
    netSoundSample(NetSoundKind::Wave, int(nSound), nullptr, nVolume, nChannel);
    if (!SoundToggle)
        return;
    dassert(nChannel >= -1 && nChannel < kChannelMax);
    SAMPLE2D *pChannel;
    if (nChannel == -1)
        pChannel = FindChannel();
    else
        pChannel = &Channel[nChannel];
    if (pChannel->hVoice > 0)
        sndKillSound(pChannel);
    pChannel->at5 = gSoundRes.Lookup(nSound, "WAV");
    if (!pChannel->at5)
        return;
    char *pData = (char*)gSoundRes.Lock(pChannel->at5);
    pChannel->hVoice = FX_Play(pData, pChannel->at5->size, 0, -1, 0, nVolume, nVolume, nVolume, nVolume, fix16_one, (intptr_t)&pChannel->hVoice);
}

void sndKillSound(SAMPLE2D *pChannel)
{
    if (pChannel->at4 & 1)
    {
        FX_EndLooping(pChannel->hVoice);
        pChannel->at4 &= ~1;
    }
    FX_StopSound(pChannel->hVoice);
}

void sndStartWavDisk(const char *pzFile, int nVolume, int nChannel)
{
    if (!SoundToggle)
        return;
    dassert(nChannel >= -1 && nChannel < kChannelMax);
    SAMPLE2D *pChannel;
    if (nChannel == -1)
        pChannel = FindChannel();
    else
        pChannel = &Channel[nChannel];
    if (pChannel->hVoice > 0)
        sndKillSound(pChannel);
    nVolume *= 80;
    nVolume = clamp(nVolume, 0, 255); // clamp to range that audiolib accepts
    int hFile = kopen4loadfrommod(pzFile, 0);
    if (hFile == -1)
        return;
    int nLength = kfilelength(hFile);
    char *pData = (char*)gSoundRes.Alloc(nLength);
    if (!pData)
    {
        kclose(hFile);
        return;
    }
    kread(hFile, pData, kfilelength(hFile));
    kclose(hFile);
    pChannel->at5 = (DICTNODE*)pData;
    pChannel->at4 |= 2;
    pChannel->hVoice = FX_Play(pData, nLength, 0, -1, 0, nVolume, nVolume, nVolume, nVolume, fix16_one, (intptr_t)&pChannel->hVoice);
}

void sndKillAllSounds(void)
{
    netSoundStopAll(false);
    for (int i = 0; i < kChannelMax; i++)
    {
        SAMPLE2D *pChannel = &Channel[i];
        if (pChannel->hVoice > 0)
            sndKillSound(pChannel);
        if (pChannel->at5)
        {
            if (pChannel->at4 & 2)
            {
#if 0
                free(pChannel->at5);
#else
                gSoundRes.Free(pChannel->at5);
#endif
                pChannel->at4 &= ~2;
            }
            else
            {
                gSoundRes.Unlock(pChannel->at5);
            }
            pChannel->at5 = 0;
        }
    }
}

void sndProcess(void)
{
    for (int i = 0; i < kChannelMax; i++)
    {
        if (Channel[i].hVoice <= 0 && Channel[i].at5)
        {
            if (Channel[i].at4 & 2)
            {
                gSoundRes.Free(Channel[i].at5);
                Channel[i].at4 &= ~2;
            }
            else
            {
                gSoundRes.Unlock(Channel[i].at5);
            }
            Channel[i].at5 = 0;
        }
    }
}

void InitSoundDevice(void)
{
#ifdef MIXERTYPEWIN
    void *initdata = (void *)win_gethwnd(); // used for DirectSound
#else
    void *initdata = NULL;
#endif
    int nStatus;
    nStatus = FX_Init(NumVoices, NumChannels, MixRate, initdata);
    if (nStatus != 0)
    {
        LOG_F(ERROR, "InitSoundDevice: %s", FX_ErrorString(nStatus));
        return;
    }
#ifdef ASS_REVERSESTEREO
    if (ReverseStereo == 1)
        FX_SetReverseStereo(!FX_GetReverseStereo());
#endif
    FX_SetVolume(FXVolume);
    FX_SetCallBack(SoundCallback);
}

void DeinitSoundDevice(void)
{
    int nStatus = FX_Shutdown();
    if (nStatus != 0)
        ThrowError(FX_ErrorString(nStatus));
}

void sndLoadGMTimbre(void)
{
    if (!sndActive || !gMidiDeviceInitialized)
        return;
    DICTNODE *hTmb = gSoundRes.Lookup("GMTIMBRE", "TMB");
    if (hTmb)
    {
        unsigned char *timbre = (unsigned char*)Xmalloc(hTmb->size);
        gSoundRes.Load(hTmb, timbre);
        if (gFMPianoFix)
        {
            static uint8_t pianobroken[13] = {
                0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00
            };
            static uint8_t pianofixed[13] = {
                0x33, 0x31, 0x5a, 0x00, 0xb2, 0xb1, 0x50, 0xf5, 0x00, 0x01, 0x00, 0x00, 0x00
            };
            if (!memcmp(&timbre[0], pianobroken, 13))
            {
                memcpy(&timbre[0], pianofixed, 13);
            }
        }
        AL_RegisterTimbreBank(timbre);
        Xfree(timbre);
    }
}

void InitMusicDevice(void)
{
    if (MusicDevice == kMusicDeviceOgg)
        return;

    int32_t status = MUSIC_Init(MusicDevice);
    if (status != MUSIC_Ok && MusicDevice != ASS_AutoDetect)
        status = MUSIC_Init(ASS_AutoDetect);
    if (status != MUSIC_Ok)
    {
        LOG_F(ERROR, "InitMusicDevice: %s", MUSIC_ErrorString(status));
        return;
    }

    if (MusicDevice == ASS_AutoDetect)
        MusicDevice = MIDI_GetDevice();
    gMidiDeviceInitialized = true;
    MUSIC_SetVolume(MusicVolume);
}

void DeinitMusicDevice(void)
{
    FX_StopAllSounds();
    if (!gMidiDeviceInitialized)
        return;

    int nStatus = MUSIC_Shutdown();
    gMidiDeviceInitialized = false;
    if (nStatus != 0)
        ThrowError(MUSIC_ErrorString(nStatus));
}

void sndTerm(void)
{
    if (!sndActive)
        return;
    sndActive = false;
    sndStopSong();
    DeinitSoundDevice();
    DeinitMusicDevice();
}
extern char *pUserSoundRFF;
void sndInit(void)
{
    memset(Channel, 0, sizeof(Channel));
    pSongPtr = NULL;
    nSongSize = 0;
    bWaveMusic = false;
    nWaveMusicHandle = -1;
    InitSoundDevice();
    InitMusicDevice();
    sndActive = true;
    sndLoadGMTimbre();
}
