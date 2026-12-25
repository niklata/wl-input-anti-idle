// SPDX-License-Identifier: MIT
// Copyright 2022-2026 Nicholas J. Kain

#include <nk/posix/safe_io.h>
#include <stdint.h>
#include <limits.h>

// POSIX says read/write/etc() with len param > SSIZE_MAX is implementation defined.
// So we avoid implementation-defined behavior with the bounding in each safe_* fn.

ssize_t nk_posix_read(int fd, void *buf, size_t len)
{
    char *cbuf = buf;
    size_t s = 0;
    if (len > SSIZE_MAX) len = SSIZE_MAX;
    while (s < len) {
        ssize_t r = read(fd, cbuf + s, len - s);
        if (r == 0)
            break;
        if (r < 0) {
            if (errno == EINTR)
                continue;
            else if ((errno == EAGAIN || errno == EWOULDBLOCK) && s > 0)
                return (ssize_t)s;
            else
                return -1;
        }
        s += (size_t)r;
    }
    return (ssize_t)s;
}

ssize_t nk_posix_write(int fd, const void *buf, size_t len)
{
    const char *cbuf = buf;
    size_t s = 0;
    if (len > SSIZE_MAX) len = SSIZE_MAX;
    while (s < len) {
        ssize_t r = write(fd, cbuf + s, len - s);
        if (r < 0) {
            if (errno == EINTR)
                continue;
            else if ((errno == EAGAIN || errno == EWOULDBLOCK) && s > 0)
                return (ssize_t)s;
            else
                return -1;
        }
        s += (size_t)r;
    }
    return (ssize_t)s;
}

ssize_t nk_posix_sendto(int fd, const void *buf, size_t len, int flags,
                        const struct sockaddr *dest_addr, socklen_t addrlen)
{
    const char *cbuf = buf;
    size_t s = 0;
    if (len > SSIZE_MAX) len = SSIZE_MAX;
    while (s < len) {
        ssize_t r = sendto(fd, cbuf + s, len - s, flags, dest_addr, addrlen);
        if (r < 0) {
            if (errno == EINTR)
                continue;
            else if ((errno == EAGAIN || errno == EWOULDBLOCK) && s > 0)
                return (ssize_t)s;
            else
                return -1;
        }
        s += (size_t)r;
    }
    return (ssize_t)s;
}

ssize_t nk_posix_recv(int fd, void *buf, size_t len, int flags)
{
    char *cbuf = buf;
    size_t s = 0;
    if (len > SSIZE_MAX) len = SSIZE_MAX;
    while (s < len) {
        ssize_t r = recv(fd, cbuf + s, len - s, flags);
        if (r == 0)
            break;
        if (r < 0) {
            if (errno == EINTR)
                continue;
            else if ((errno == EAGAIN || errno == EWOULDBLOCK) && s > 0)
                return (ssize_t)s;
            else
                return -1;
        }
        s += (size_t)r;
    }
    return (ssize_t)s;
}
