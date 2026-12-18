#ifndef BROWSER_NET_H
#define BROWSER_NET_H

#include <cstddef>

#ifdef __EMSCRIPTEN__
// Associate the selected server's IPv4:port with its browser transport.
bool browserNetSetJoinTarget(const char *endpoint, const char *url);

// Directory rows use tab-separated endpoint, name, map, mode, player count,
// max players, password flag, and join URL. Poll returns 0 while pending,
// the response length including its terminator on success, or -1 on failure.
int browserNetRequestDirectory();
int browserNetPollDirectory(int request, char *response, std::size_t capacity);
void browserNetCancelDirectory(int request);
#endif

#endif
