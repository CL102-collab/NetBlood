// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <cstddef>
#ifdef _WIN32
# include "windows_inc.h"
# include <wincrypt.h>
#else
# include <cstdio>
#endif

inline bool netSecureRandom(void* destination, std::size_t size)
{
    if (!size) return true;
    if (!destination) return false;
#ifdef _WIN32
    DWORD const length = static_cast<DWORD>(size);
    if (length != size) return false;
    HCRYPTPROV provider;
    if (!CryptAcquireContext(&provider, nullptr, nullptr, PROV_RSA_FULL, CRYPT_VERIFYCONTEXT))
        return false;
    bool const ready = CryptGenRandom(provider, length, static_cast<BYTE*>(destination)) != 0;
    CryptReleaseContext(provider, 0);
#else
    auto* random = std::fopen("/dev/urandom", "rb");
    if (!random) return false;
    bool const ready = std::fread(destination, 1, size, random) == size;
    std::fclose(random);
#endif
    return ready;
}
