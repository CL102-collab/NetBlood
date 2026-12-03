// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <string>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#elif defined(__linux__)
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

namespace urireg
{
#if defined(_WIN32)
inline bool windowsError(std::string& error, char const* operation, LONG code)
{
    error = std::string(operation) + " (Windows error " + std::to_string(code) + ").";
    return false;
}

inline bool registryHandlerExists(HKEY root, std::wstring const& key, wchar_t const* name,
                                  bool& exists, std::string& error)
{
    HKEY handle;
    LONG status = RegOpenKeyExW(root, key.c_str(), 0, KEY_QUERY_VALUE, &handle);
    if (status == ERROR_SUCCESS)
    {
        status = RegQueryValueExW(handle, name, nullptr, nullptr, nullptr, nullptr);
        RegCloseKey(handle);
    }
    exists = status == ERROR_SUCCESS;
    return exists || status == ERROR_FILE_NOT_FOUND || status == ERROR_PATH_NOT_FOUND
        || windowsError(error, "Cannot check the URL handler", status);
}

struct RegistrationMutex
{
    explicit RegistrationMutex(wchar_t const* name) : handle(CreateMutexW(nullptr, FALSE, name)) {}

    bool acquire(std::string& error)
    {
        if (!handle)
            return windowsError(error, "Cannot create a URL handler registration lock", GetLastError());
        DWORD const status = WaitForSingleObject(handle, INFINITE);
        locked = status == WAIT_OBJECT_0 || status == WAIT_ABANDONED;
        return locked || windowsError(error, "Cannot lock URL handler registration", GetLastError());
    }

    ~RegistrationMutex()
    {
        if (locked) ReleaseMutex(handle);
        if (handle) CloseHandle(handle);
    }

    HANDLE const handle;
    bool locked = false;
};

inline bool defaultHandlerExists(std::wstring const& protocol, std::wstring const& key,
                                 bool& exists, std::string& error)
{
    std::wstring const userChoice = L"Software\\Microsoft\\Windows\\Shell\\Associations\\UrlAssociations\\"
                                    + protocol + L"\\UserChoice";
    if (!registryHandlerExists(HKEY_CURRENT_USER, userChoice, L"ProgId", exists, error))
        return false;
    if (exists)
        return true;
    // Check both the per-user key and the merged user/system view.
    if (!registryHandlerExists(HKEY_CURRENT_USER, key, L"URL Protocol", exists, error))
        return false;
    return exists || registryHandlerExists(HKEY_CLASSES_ROOT, protocol, L"URL Protocol", exists, error);
}
#elif defined(__linux__)
inline bool posixError(std::string& error, std::string const& operation, int code = errno)
{
    error = operation + ": " + std::strerror(code) + ".";
    return false;
}

// Serialize our updates to mimeapps.list across concurrent game launches.
struct RegistrationLock
{
    explicit RegistrationLock(std::string const& config)
        : fd(open(config.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC)) {}

    ~RegistrationLock() { if (fd >= 0) close(fd); }

    bool acquire(std::string& error) const
    {
        if (fd < 0)
            return posixError(error, "Cannot open the URL handler configuration directory");
        int result;
        do { result = flock(fd, LOCK_EX); }
        while (result != 0 && errno == EINTR);
        return result == 0 || posixError(error, "Cannot lock URL handler registration");
    }

    int const fd;
};

inline bool waitForXdgMime(pid_t child, int& status, std::string& error)
{
    pid_t waited;
    do { waited = waitpid(child, &status, 0); }
    while (waited < 0 && errno == EINTR);
    return waited >= 0 || posixError(error, "Cannot wait for xdg-mime");
}

inline bool defaultHandlerExists(std::string const& mime, bool& exists, std::string& error)
{
    int output[2];
    if (pipe(output) != 0)
        return posixError(error, "Cannot query the default URL handler");
    pid_t const child = fork();
    if (child < 0)
    {
        int const failure = errno;
        close(output[0]);
        close(output[1]);
        return posixError(error, "Cannot start xdg-mime", failure);
    }
    if (!child)
    {
        close(output[0]);
        if (output[1] != STDOUT_FILENO)
        {
            if (dup2(output[1], STDOUT_FILENO) < 0)
                _exit(126);
            close(output[1]);
        }
        execlp("xdg-mime", "xdg-mime", "query", "default", mime.c_str(), static_cast<char*>(nullptr));
        _exit(errno == ENOENT ? 127 : 126);
    }
    close(output[1]);
    exists = false;
    char buffer[256];
    ssize_t count;
    do
    {
        count = read(output[0], buffer, sizeof(buffer));
        for (ssize_t i = 0; i < count && !exists; ++i)
            exists = !std::strchr(" \t\r\n", buffer[i]);
    }
    while (count > 0 || (count < 0 && errno == EINTR));
    int const readError = count < 0 ? errno : 0;
    close(output[0]);
    int status;
    if (!waitForXdgMime(child, status, error))
        return false;
    if (readError)
        return posixError(error, "Cannot read the default URL handler", readError);
    if (WIFEXITED(status))
    {
        int const code = WEXITSTATUS(status);
        // Some desktop backends use exit status 4 for an empty query result.
        if (code == 0 || (code == 4 && !exists))
            return true;
        if (code == 127)
        {
            error = "xdg-mime is missing. Install xdg-utils to register connection links.";
            return false;
        }
    }
    error = "xdg-mime could not check the default URL handler.";
    return false;
}
#endif
} // namespace urireg
