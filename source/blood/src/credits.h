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
#pragma once

#include <cstdint>

void credLogosDos(void);
void credReset(void);
bool credPlayMovie(const char *video, const char *wave, int32_t waveResource, bool retrySmkInMovieDirectory = false);

// Nonblocking cooperative playback. The caller owns event/network pumping,
// elapsed real time, skipping, and presentation with videoNextPage().
bool credCinematicBegin(const char *video, const char *wave, int waveResource);
bool credCinematicFrame(unsigned elapsedMs);
void credCinematicEnd();
void credCinematicDrawWaiting();
void credCinematicDrawSkip(float progress);
