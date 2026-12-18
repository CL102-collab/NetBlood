// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#ifdef __EMSCRIPTEN__
#include "build.h"

#include <cstdlib>
#include <cstring>
#include <vector>

namespace browser
{
constexpr char gameDirectory[] = "/game";
constexpr char assetsDirectory[] = "/assets";

struct VideoOptions
{
    bool parse(int& argc, char const* const*& argv)
    {
        arguments.push_back(argv[0]);
        for (int i = 1; i < argc; ++i)
        {
            if (std::strcmp(argv[i], "-web-video") != 0)
            {
                arguments.push_back(argv[i]);
                continue;
            }
            if (++i == argc || !parseMode(argv[i]))
                return false;
        }
        argc = static_cast<int>(arguments.size());
        arguments.push_back(nullptr);
        argv = arguments.data();
        return true;
    }

    template <class VideoSettings>
    void apply(VideoSettings& settings) const
    {
        settings.fullscreen = 0;
        if (width == 0)
            return;
        settings.xdim = width;
        settings.ydim = height;
        settings.bpp = depth;
#ifdef USE_OPENGL
        glrendmode = REND_POLYMOST;
#endif
    }

private:
    bool parseMode(char const* value)
    {
        char* next;
        long const parsedWidth = std::strtol(value, &next, 10);
        if (next == value || *next != 'x' || parsedWidth < MINXDIM || parsedWidth > MAXXDIM)
            return false;
        value = next + 1;
        long const parsedHeight = std::strtol(value, &next, 10);
        if (next == value || *next != 'x' || parsedHeight < MINYDIM || parsedHeight > MAXYDIM)
            return false;
        value = next + 1;
        long const parsedDepth = std::strtol(value, &next, 10);
        if (next == value || *next != '\0' || (parsedDepth != 8 && parsedDepth != 32))
            return false;
        width = static_cast<int>(parsedWidth);
        height = static_cast<int>(parsedHeight);
        depth = static_cast<int>(parsedDepth);
        return true;
    }

    std::vector<char const*> arguments;
    int width = 0, height = 0, depth = 0;
};
}
#endif
