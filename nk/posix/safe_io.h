#ifndef NKLIB_POSIX_SAFE_IO_H_
#define NKLIB_POSIX_SAFE_IO_H_

// SPDX-License-Identifier: MIT
// Copyright 2022-2026 Nicholas J. Kain

#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <sys/uio.h>
#include <sys/socket.h>
#include <sys/types.h>

#ifdef __cplusplus
extern "C" {
#endif

/* returns -1 on error, >= 0 and equal to # chars read on success */
ssize_t nk_posix_read(int fd, void *buf, size_t len);

/* returns -1 on error, >= 0 and equal to # chars written on success */
ssize_t nk_posix_write(int fd, const void *buf, size_t len);

/* returns -1 on error, >= 0 and equal to # chars written on success */
ssize_t nk_posix_sendto(int fd, const void *buf, size_t len, int flags,
                        const struct sockaddr *dest_addr, socklen_t addrlen);

/* returns -1 on error, >= 0 and equal to # chars read on success */
ssize_t nk_posix_recv(int fd, void *buf, size_t len, int flags);

#ifdef __cplusplus
}
#endif

/* returns -1 on error, >= 0 and equal to # chars written on success */
static inline ssize_t nk_posix_writev(int fd, const struct iovec *iov, int iovcnt)
{
    for (;;) {
        ssize_t r = writev(fd, iov, iovcnt);
        if (r < 0) {
            if (errno == EINTR)
                continue;
            return -1;
        }
        return r;
    }
}

static inline ssize_t nk_posix_readv(int fd, const struct iovec *iov, int iovcnt)
{
    for (;;) {
        ssize_t r = readv(fd, iov, iovcnt);
        if (r < 0) {
            if (errno == EINTR)
                continue;
            return -1;
        }
        return r;
    }
}

static inline ssize_t nk_posix_recvmsg(int fd, struct msghdr *msg, int flags)
{
    ssize_t r;
  retry:
    r = recvmsg(fd, msg, flags);
    if (r < 0 && errno == EINTR)
        goto retry;
    return r;
}

static inline int nk_posix_truncate(const char *path, off_t length)
{
    int r;
retry:
    r = truncate(path, length);
    if (r < 0 && errno == EINTR)
        goto retry;
    return r;
}

static inline int nk_posix_ftruncate(int fd, off_t length)
{
    int r;
retry:
    r = ftruncate(fd, length);
    if (r < 0 && errno == EINTR)
        goto retry;
    return r;
}

// NOTE! doesn't automatically set errno
static inline int nk_posix_fallocate(int fd, off_t offset, off_t len)
{
    int err;
retry:
    err = posix_fallocate(fd, offset, len);
    if (err && err == EINTR)
        goto retry;
    return err;
}

#endif
