// SPDX-License-Identifier: GPL-2.0-or-later
// Join password policy and the Hello proof extension.
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

namespace netpassword
{
constexpr size_t MaxBytes = 128;
constexpr const char* MissingReason = "Server password required";
constexpr const char* IncorrectReason = "Incorrect server password";
constexpr const char* InvalidReason = "Invalid server password";
constexpr const char* ChangedReason = "Server password settings changed. Reconnect to authenticate.";
constexpr const char* UpgradeClientReason = "Secure join password authentication is required. Update your game and reconnect.";
constexpr const char* UnavailableReason = "Server password authentication is unavailable. Try again later.";
constexpr uint32_t ProofTag = 0x3141504eu; // NPA1

inline bool validate(const std::string& password, std::string& error)
{
    if (password.size() > MaxBytes)
    {
        error = "Password must be at most 128 bytes.";
        return false;
    }
    for (unsigned char character : password)
        if (character < 32 || character == 127)
        {
            error = "Password cannot contain control characters.";
            return false;
        }
    error.clear();
    return true;
}

inline bool isRejection(const std::string& reason)
{
    return reason == MissingReason || reason == IncorrectReason || reason == InvalidReason || reason == ChangedReason;
}
}
