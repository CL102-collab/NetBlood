/*
 * NNBuild addition, not part of upstream quicly or picotls.
 *
 * quicly and picotls include the POSIX socket headers for a handful of types
 * (sockaddr, sockaddr_in6, socklen_t, struct iovec); neither library opens a
 * socket. Windows keeps those types in Winsock, so on Windows this directory
 * goes on the include path and stands in for <sys/socket.h>, <netinet/in.h>,
 * <netinet/ip.h> and <arpa/inet.h>. It is never used on other systems.
 */
#ifndef NNBUILD_WIN32_COMPAT_SYS_SOCKET_H
#define NNBUILD_WIN32_COMPAT_SYS_SOCKET_H

#include <winsock2.h>
#include <ws2tcpip.h>
#include <stddef.h>

/* Winsock has no name for the type of a port number. */
typedef unsigned short in_port_t;

/* Winsock has no iovec; quicly_send() fills an array of these. */
struct iovec {
    void *iov_base;
    size_t iov_len;
};

#endif
