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
#include "baselayer.h"
#include "compat.h"
#include "common_game.h"
#include "cosmeticrandom.h"
#include "qav.h"
#include "tile.h"
#include "sfx.h"
#include "sound.h"

#define kMaxClients 64
static void (*clientCallback[kMaxClients])(int, void *);
static int nClients;


int qavRegisterClient(void(*pClient)(int, void *))
{
    dassert(nClients < kMaxClients);
    clientCallback[nClients] = pClient;

    return nClients++;
}

static void DrawFrame(int x, int y, TILE_FRAME const &tile, int stat, int shade, int palnum, int uniqid,
                      bool useSpriteHistory, vec4<int64_t> const &offset)
{
    stat |= tile.stat;
    int angle = tile.angle;
    int olduniqid = guniqhudid;
    if (stat & 0x100)
    {
        angle = (angle+1024)&2047;
        stat &= ~0x100;
        stat ^= 0x4;
    }

    if (stat & kQavOrientationLeft)
        stat |= 256;

    const int64_t originScale = (stat & kQavOrientationQ16) ? 1 : 65536;
    const int32_t sx = int32_t(x * originScale + int64_t(tile.x) * 65536 + offset.x);
    const int32_t sy = int32_t(y * originScale + int64_t(tile.y) * 65536 + offset.y);

    if (stat & RS_LERP)
        guniqhudid = uniqid;
    else
        guniqhudid = 0;

    // Keep the HUD model ID when this pose has already been interpolated.
    if (!useSpriteHistory)
    {
        stat &= ~RS_LERP;
        angle = int((angle + offset.a) & 2047);
    }
    stat &= ~(kQavOrientationLeft | kQavOrientationQ16);
    if (palnum <= 0)
        palnum = tile.palnum;
    rotatesprite(sx, sy, int(tile.z + offset.z), angle,
                 tile.picnum, ClipRange(tile.shade + shade, -128, 127), palnum, stat,
                 windowxy1.x, windowxy1.y, windowxy2.x, windowxy2.y);
    guniqhudid = olduniqid;
}

void QAV::Draw(int ticks, int stat, int shade, int palnum, int uniqid, int subtick)
{
    dassert(ticksPerFrame > 0);
    const int nFrame = ticks / ticksPerFrame;
    dassert(nFrame >= 0 && nFrame < nFrames);
    auto const &frame = frames[nFrame];
    const bool useSpriteHistory = subtick < 0;
    // Independently timed QAVs blend adjacent authored poses using their own
    // playback time. Input commands and snapshots can arrive between poses.
    const int fraction = !useSpriteHistory && (stat & RS_LERP) && r_rotatespriteinterp && nFrame + 1 < nFrames
        ? int(((ticks % ticksPerFrame) * 65536LL + subtick) / ticksPerFrame) : 0;
    for (int i = 0; i < 8; i++)
    {
        auto const &tile = frame.tiles[i];
        if (tile.picnum <= 0) continue;

        vec4<int64_t> offset{};
        if (fraction)
        {
            auto const &next = frames[nFrame + 1].tiles[i];
            const int angleDelta = ((next.angle - tile.angle + 1024) & 2047) - 1024;
            // Art and orientation changes can be cuts between unrelated poses.
            if (next.picnum == tile.picnum && !((next.stat ^ tile.stat) & ~RS_TRANS_MASK) && angleDelta != -1024)
            {
                offset.x = (int64_t(next.x) - tile.x) * fraction;
                offset.y = (int64_t(next.y) - tile.y) * fraction;
                offset.z = ((int64_t(next.z) - tile.z) * fraction) >> 16;
                if (!((stat | tile.stat) & RS_NOANGLERP))
                    offset.a = mulscale16(angleDelta, fraction);
            }
        }
        DrawFrame(x, y, tile, stat, shade, palnum, uniqid + i, useSpriteHistory, offset);
    }
}

void QAV::Play(int start, int end, int nCallback, void *pData)
{
    dassert(ticksPerFrame > 0);
    int frame;
    int ticks;
    if (start < 0)
        frame = (start + 1) / ticksPerFrame;
    else
        frame = start / ticksPerFrame + 1;
    
    for (ticks = ticksPerFrame * frame; ticks <= end; frame++, ticks += ticksPerFrame)
    {
        if (frame >= 0 && frame < nFrames)
        {
            FRAMEINFO *pFrame = &frames[frame];
            SOUNDINFO *pSound = &pFrame->sound;
            
            // by NoOne: handle Sound kill flags
            if (!VanillaMode() && pSound->sndFlags > 0 && pSound->sndFlags <= kFlagSoundKillAll) {
                for (int i = 0; i < nFrames; i++) {
                    FRAMEINFO* pFrame2 = &frames[i];
                    SOUNDINFO* pSound2 = &pFrame2->sound;
                    if (pSound2->sound != 0) {
                        if (pSound->sndFlags != kFlagSoundKillAll && pSound2->priority != pSound->priority) continue;
                        else if (nSprite >= 0) {
                            // We need stop all sounds in a range
                            for (int a = 0; a <= pSound2->sndRange; a++)
                                sfxKill3DSound(&sprite[nSprite], -1, pSound2->sound + a);
                        } else {
                            sndKillAllSounds();
                        }
                    }
                }
            }

            if (pSound->sound > 0) {
                int sound = pSound->sound;
                
                if (pSound->sndRange > 0 && !VanillaMode())
                {
                    int const variants = pSound->sndRange == 1 ? 2 : pSound->sndRange;
                    // Menu and choke animations play from Draw and must not
                    // advance the simulation RNG. Gameplay QAVs retain their
                    // original draws for legacy demo synchronization.
                    sound += nCallback == -1 && pData == nullptr
                        ? CosmeticRandom(variants) : Random(variants);
                }
                
                if (nSprite == -1) PlaySound(sound);
                else PlaySound3D(&sprite[nSprite], sound, 16+pSound->priority, 6);
            }
            
            if (pFrame->nCallbackId > 0 && nCallback != -1) {
                clientCallback[nCallback](pFrame->nCallbackId, pData);
            }
        }
    }
}

void QAV::Preload(void)
{
    for (int i = 0; i < nFrames; i++)
    {
        for (int j = 0; j < 8; j++)
        {
            if (frames[i].tiles[j].picnum >= 0)
                tilePreloadTile(frames[i].tiles[j].picnum);
        }
    }
}

void QAV::Precache(void)
{
    for (int i = 0; i < nFrames; i++)
    {
        for (int j = 0; j < 8; j++)
        {
            if (frames[i].tiles[j].picnum >= 0)
                tilePrecacheTile(frames[i].tiles[j].picnum, 0);
        }
    }
}
