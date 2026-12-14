// SPDX-License-Identifier: GPL-2.0-only
#pragma once

#include <cerrno>
#include <cstdio>
#include <ctime>
#include <fcntl.h>
#include <string>
#include <sys/stat.h>
#ifdef _WIN32
# include <io.h>
#else
# include <unistd.h>
#endif

namespace packetdemo
{
inline FILE *openAutoRecording(char const *extension, std::string &path)
{
    std::time_t const now = std::time(nullptr);
    std::tm const *utc = std::gmtime(&now);
    char timestamp[16];
    if (!utc || !std::strftime(timestamp, sizeof(timestamp), "%Y%m%d-%H%M%S", utc))
        return nullptr;

    for (int suffix = 0; suffix < 1000; ++suffix)
    {
        char name[64];
        std::snprintf(name, sizeof(name), "auto-%s-%03d%s", timestamp, suffix, extension);
#ifdef _WIN32
        int const descriptor = _open(name, _O_WRONLY | _O_CREAT | _O_EXCL | _O_BINARY, _S_IREAD | _S_IWRITE);
#else
        int const descriptor = open(name, O_WRONLY | O_CREAT | O_EXCL, 0600);
#endif
        if (descriptor < 0)
        {
            if (errno == EEXIST)
                continue;
            return nullptr;
        }

#ifdef _WIN32
        FILE *const file = _fdopen(descriptor, "wb");
#else
        FILE *const file = fdopen(descriptor, "wb");
#endif
        if (file)
            path = name;
        else
        {
#ifdef _WIN32
            _close(descriptor);
#else
            close(descriptor);
#endif
            std::remove(name);
        }
        return file;
    }
    return nullptr;
}
}
