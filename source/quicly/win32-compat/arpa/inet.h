/* NNBuild addition, not part of upstream: see ../sys/socket.h. */
#ifndef NNBUILD_WIN32_COMPAT_ARPA_INET_H
#define NNBUILD_WIN32_COMPAT_ARPA_INET_H

#include "../sys/socket.h"
#include <stdio.h>
#include <string.h>

/*
 * inet_ntop() and inet_pton() only exist in Windows Vista and later, and the
 * 32-bit build still runs on Windows XP. The libraries use them for two things
 * a game host never does: printing an address in a trace line, and a TLS
 * client checking whether a server name is an IP address. These stand-ins keep
 * the import out of the program: the first prints the address, the second
 * always answers "not an address".
 */
static inline const char *nnbuild_inet_ntop(int af, const void *src, char *dst, size_t size)
{
    const unsigned char *b = (const unsigned char *)src;
    if (af == AF_INET)
        snprintf(dst, size, "%u.%u.%u.%u", b[0], b[1], b[2], b[3]);
    else if (af == AF_INET6)
        snprintf(dst, size, "%x:%x:%x:%x:%x:%x:%x:%x", b[0] << 8 | b[1], b[2] << 8 | b[3], b[4] << 8 | b[5], b[6] << 8 | b[7],
                 b[8] << 8 | b[9], b[10] << 8 | b[11], b[12] << 8 | b[13], b[14] << 8 | b[15]);
    else
        return NULL;
    return dst;
}

static inline int nnbuild_inet_pton(int af, const char *src, void *dst)
{
    (void)af;
    (void)src;
    (void)dst;
    return 0;
}

#undef inet_ntop
#undef inet_pton
#define inet_ntop nnbuild_inet_ntop
#define inet_pton nnbuild_inet_pton

#endif
