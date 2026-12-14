// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace netmaster
{
struct Registration;

namespace detail
{
struct Master
{
    std::string host;
    uint16_t listPort = 28900, heartbeatPort = 27900;
};

// Comma/whitespace-separated hosts with optional :listPort[:heartbeatPort].
// IPv6 literals use brackets. An empty value disables the master network.
std::vector<Master> parseMasters(const char* config);
std::string registrationError(const Registration& registration);
std::string validate(const std::string& challenge, const std::string& cipher);

bool startWorker(std::function<void()> job);

class SocketRuntime
{
public:
    SocketRuntime();
    ~SocketRuntime();
    SocketRuntime(const SocketRuntime&) = delete;
    SocketRuntime& operator=(const SocketRuntime&) = delete;
    bool ready() const { return m_ready; }

private:
    bool m_ready;
};
}
}
