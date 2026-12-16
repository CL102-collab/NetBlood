// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <string>

inline std::string::size_type CONFIG_FilenameStart(const std::string& path)
{
    auto const separator = path.find_last_of("/\\");
    if (separator != std::string::npos)
        return separator + 1;
#ifdef _WIN32
    if (path.size() >= 2 && path[1] == ':')
        return 2;
#endif
    return 0;
}

inline std::string CONFIG_ScriptPath(std::string path, const char* suffix)
{
    auto const extension = path.find_last_of('.');
    if (extension != std::string::npos && extension > CONFIG_FilenameStart(path))
        path.resize(extension);
    path += suffix;
    return path;
}
